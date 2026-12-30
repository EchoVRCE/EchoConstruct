#include <echo/document-model/minted_name.hpp>
#include <echo/scripting/graph_commands.hpp>
#include "codegen_internal.hpp"
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/screen_nodes.hpp>

#include <bit>
#include <variant>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/document.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <unordered_set>
#include <span>
#include <echo/scripting/custom_step.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/helper_classes.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/model_parts.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo/scripting/target_sets.hpp>
#include <echo/scripting/port_roles.hpp>
#include <echo/scripting/server_inputs.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/scripting/timeline_clips.hpp>
#include <sstream>
#include <tuple>
#include <unordered_map>

namespace echo::script {
namespace {

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

std::vector<std::vector<std::string>> read_tsv(const std::filesystem::path& path, bool& opened) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(path);
    opened = static_cast<bool>(in);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> row;
        std::size_t start = 0;
        for (;;) {
            const std::size_t tab = line.find('\t', start);
            row.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
            if (tab == std::string::npos) break;
            start = tab + 1;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

std::optional<u64> parse_hex(std::string_view s) {
    if (s.starts_with("0x") || s.starts_with("0X")) s.remove_prefix(2);
    u64 v{};
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

std::string upper(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// "R15NetChangeTeamNode" -> "R15 Net Change Team"
std::string friendly_name(std::string_view name) {
    for (std::string_view suffix : {std::string_view("Expression"), std::string_view("Node")}) {
        if (name.size() > suffix.size() && name.ends_with(suffix)) {
            name.remove_suffix(suffix.size());
            break;
        }
    }
    std::string out;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const auto is_up = [&](std::size_t k) { return std::isupper(static_cast<unsigned char>(name[k])) != 0; };
        const auto is_low = [&](std::size_t k) { return std::islower(static_cast<unsigned char>(name[k])) != 0; };
        const auto is_digit = [&](std::size_t k) { return std::isdigit(static_cast<unsigned char>(name[k])) != 0; };
        if (i > 0 && is_up(i) &&
            (is_low(i - 1) || is_digit(i - 1) || (i + 1 < name.size() && is_low(i + 1) && is_up(i - 1)))) {
            out.push_back(' ');
        }
        out.push_back(name[i]);
    }
    return out;
}

// The DLLs spell a class bound under a sibling's hash in upper case only ("DEBUGPRINTERRORNODE" beside
// "DebugPrintNode"): the name keeps the sibling's words where the two agree, so it reads "DebugPrintErrorNode".
std::string alias_name(std::string_view cls, std::string_view sibling) {
    const std::string up = upper(sibling);
    const auto boundary = [&](std::size_t i) {
        return i == 0 || i == sibling.size() || std::isupper(static_cast<unsigned char>(sibling[i])) != 0;
    };
    const std::size_t limit = std::min(cls.size(), up.size());
    std::size_t prefix = 0;
    while (prefix < limit && cls[prefix] == up[prefix]) ++prefix;
    while (!boundary(prefix)) --prefix;
    std::size_t suffix = 0;
    while (suffix < limit - prefix && cls[cls.size() - 1 - suffix] == up[up.size() - 1 - suffix]) ++suffix;
    while (!boundary(up.size() - suffix)) --suffix;
    if (prefix == 0 || suffix == 0 || prefix + suffix >= cls.size()) return std::string(cls);
    std::string middle(cls.substr(prefix, cls.size() - prefix - suffix));
    for (std::size_t i = 1; i < middle.size(); ++i) middle[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(middle[i])));
    return std::string(sibling.substr(0, prefix)) + middle + std::string(sibling.substr(sibling.size() - suffix));
}

bool is_identifier(std::string_view s) {
    if (s.empty() || std::isdigit(static_cast<unsigned char>(s[0]))) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    });
}

const CatalogPort* port_of(const NodeTypeInfo& e, std::string_view port) {
    for (const CatalogPort& p : e.ports) {
        if (p.name == port) return &p;
    }
    return nullptr;
}

const CatalogExit* exit_of(const std::vector<CatalogExit>& exits, u32 ordinal) {
    for (const CatalogExit& x : exits) {
        if (x.ordinal == ordinal) return &x;
    }
    return nullptr;
}

}  // namespace

std::string_view vector_port_axes(const NodeTypeInfo& e, std::string_view whole, bool output) {
    const bool four = std::ranges::any_of(e.ports, [&](const CatalogPort& p) {
        return p.output == output && p.name.size() == whole.size() + 2 && p.name.starts_with(whole) && p.name.ends_with(".w");
    });
    return four ? "xyzw" : "xyz";
}

// The 2D input of a value node that input `port` names one part of (`p0.x`); it is listed only while something feeds it.
static const CatalogPort* real2_input_of(const NodeTypeInfo& e, std::string_view port) {
    if (port.ends_with(".fparam")) port.remove_suffix(7);
    if (!e.is_expression || port.size() < 3 || port[port.size() - 2] != '.' || (port.back() != 'x' && port.back() != 'y')) return nullptr;
    const auto p = std::ranges::find_if(e.ports, [&](const CatalogPort& q) {
        return !q.output && q.type == PinType::Real2 && q.name == port.substr(0, port.size() - 2);
    });
    return p == e.ports.end() ? nullptr : &*p;
}

const CatalogPort* vector_input_of(const NodeTypeInfo& e, std::string_view port) {
    if (!e.is_expression || port.size() < 3 || port[port.size() - 2] != '.') return nullptr;
    const std::string_view base = port.substr(0, port.size() - 2);
    for (const CatalogPort& p : e.ports) {
        if (p.output || p.type != PinType::Vector || p.name != base) continue;
        return vector_port_axes(e, base, false).find(port.back()) != std::string_view::npos ? &p : nullptr;
    }
    return nullptr;
}

namespace {

Edit refuse(std::string why) { return {std::nullopt, std::move(why)}; }
Edit refuse_unchanged(std::string why) { return {std::nullopt, std::move(why), true}; }
Edit accept(AuthoredGraph g) { return {std::move(g), {}}; }

std::string_view var_kind_word(VarKind k) {
    switch (k) {
        case VarKind::Real:   return "number";
        case VarKind::Int:    return "integer";
        case VarKind::Flag:
        case VarKind::Bool:   return "true/false";
        case VarKind::String: return "text";
        default:              return var_kind_name(k);
    }
}

// The operator nodes, each a DAG over codegen_expr.cpp's proven operator vocabulary. `inputs` types
// the input ports in order (f number, i integer, b true/false).
struct OperatorDef {
    const char* name;
    const char* friendly;
    const char* category;
    const char* inputs;
    char        result;
    const char* steps;   // '|'-separated
};

constexpr OperatorDef kOperatorNodes[] = {
    {"AddNumbers", "Add (number)", "Math", "ff", 'f', "fadd 0 1"},
    {"SubtractNumbers", "Subtract (number)", "Math", "ff", 'f', "fsub 0 1"},
    {"MultiplyNumbers", "Multiply (number)", "Math", "ff", 'f', "fmul 0 1"},
    {"DivideNumbers", "Divide (number)", "Math", "ff", 'f', "fdiv 0 1"},
    // stock's real divide: dividing by zero logs and keeps the dividend
    {"SafeDivideNumbers", "Safe Divide (number)", "Math", "ff", 'f', "fdivz 0 1"},
    // stock's REALROUND: to the given number of decimal places, halves rounded up
    {"RoundNumber", "Round (number)", "Math", "fi", 'f', "fround 0 1"},
    // stock's float to a whole power, by squaring; a negative power gives 1 / the positive one
    {"PowerNumber", "Whole Power (number)", "Math", "fi", 'f', "fpowi 0 1"},
    // stock's REAL4LERP, one lane: (1 - blend) * start + blend * end
    {"LerpNumber", "Lerp (number)", "Math", "fff", 'f', "flerp 0 1 2"},
    {"MinNumber", "Min (number)", "Math", "ff", 'f', "fmin 0 1"},
    {"MaxNumber", "Max (number)", "Math", "ff", 'f', "fmax 0 1"},
    {"AbsNumber", "Absolute (number)", "Math", "f", 'f', "fabs 0"},
    {"NegateNumber", "Negate (number)", "Math", "f", 'f', "fneg 0"},
    // the engine's NRadMath float math, the same steps stock runs
    {"SineNumber", "Sine (number)", "Math", "f", 'f', "fsin 0"},
    {"InverseSqrtNumber", "Inverse Square Root (number)", "Math", "f", 'f', "finvsqrt 0"},
    {"ArcTangentNumber", "Arc Tangent (number)", "Math", "f", 'f', "fatan 0"},
    // stock's ACOSEXPRESSION, its indegrees member off and on: InvCos, then times 180/pi
    {"AcosExpression", "Acos (number)", "Math", "f", 'f', "facos 0"},
    {"AcosDegreesExpression", "Acos in Degrees (number)", "Math", "f", 'f', "facos 0|f 42652ee1|fmul #0 #1"},
    {"AddIntegers", "Add (integer)", "Math", "ii", 'i', "iadd 0 1"},
    {"SubtractIntegers", "Subtract (integer)", "Math", "ii", 'i', "isub 0 1"},
    {"MultiplyIntegers", "Multiply (integer)", "Math", "ii", 'i', "imul 0 1"},
    {"DivideIntegers", "Divide (integer)", "Math", "ii", 'i', "idiv 0 1"},
    {"RemainderIntegers", "Remainder (integer)", "Math", "ii", 'i', "irem 0 1"},
    {"BitwiseAndIntegers", "Bitwise And (integer)", "Math", "ii", 'i', "iand 0 1"},
    {"BitwiseOrIntegers", "Bitwise Or (integer)", "Math", "ii", 'i', "ior 0 1"},
    {"BitwiseXorIntegers", "Bitwise Xor (integer)", "Math", "ii", 'i', "ixor 0 1"},
    {"ShiftLeftInteger", "Shift Left (integer)", "Math", "ii", 'i', "ishl 0 1"},
    // stock's integers are signed: a right shift keeps the sign (sar)
    {"ShiftRightInteger", "Shift Right (integer)", "Math", "ii", 'i', "isar 0 1"},
    // the compiler's signed-division idiom shifts the sign bit down unsigned (shr)
    {"ShiftRightUnsignedInteger", "Shift Right Unsigned (integer)", "Math", "ii", 'i', "ishr 0 1"},
    // the same idiom divides by a constant through the high half of a signed product (one-operand imul)
    {"MultiplyHighInteger", "Multiply High (integer)", "Math", "ii", 'i', "imulhi 0 1"},
    {"GreaterNumber", "Greater (number)", "Compare", "ff", 'b', "fgt 0 1"},
    {"GreaterOrEqualNumber", "Greater or Equal (number)", "Compare", "ff", 'b', "fge 0 1"},
    {"LessNumber", "Less (number)", "Compare", "ff", 'b', "fgt 1 0"},
    {"LessOrEqualNumber", "Less or Equal (number)", "Compare", "ff", 'b', "fge 1 0"},
    {"EqualNumber", "Equal (number)", "Compare", "ff", 'b', "fne 0 1|not #0"},
    {"NotEqualNumber", "Not Equal (number)", "Compare", "ff", 'b', "fne 0 1"},
    {"EitherNotANumber", "Either Is Not a Number", "Compare", "ff", 'b', "funo 0 1"},
    {"EqualOrNotANumber", "Equal or Not a Number", "Compare", "ff", 'b', "fue 0 1"},
    {"GreaterInteger", "Greater (integer)", "Compare", "ii", 'b', "igt 0 1"},
    {"GreaterOrEqualInteger", "Greater or Equal (integer)", "Compare", "ii", 'b', "ige 0 1"},
    {"LessInteger", "Less (integer)", "Compare", "ii", 'b', "ilt 0 1"},
    {"LessOrEqualInteger", "Less or Equal (integer)", "Compare", "ii", 'b', "ile 0 1"},
    {"EqualInteger", "Equal (integer)", "Compare", "ii", 'b', "ieq 0 1"},
    {"NotEqualInteger", "Not Equal (integer)", "Compare", "ii", 'b', "ine 0 1"},
    {"Not", "Not", "Logic", "b", 'b', "not 0"},
    {"And", "And", "Logic", "bb", 'b', "sel 0 1 0"},
    {"Or", "Or", "Logic", "bb", 'b', "sel 0 0 1"},
    {"SelectNumber", "Select (number)", "Logic", "bff", 'f', "sel 0 1 2"},
    {"SelectInteger", "Select (integer)", "Logic", "bii", 'i', "sel 0 1 2"},
    {"SelectBool", "Select (true/false)", "Logic", "bbb", 'b', "sel 0 1 2"},
    {"SelectSymbol", "Select (symbol)", "Logic", "bqq", 'q', "sel 0 1 2"},
    {"SelectText", "Select (text)", "Logic", "bss", 's', "sel 0 1 2"},
    // stock's ACTORCONDITION: one whole actor or the other
    {"SelectActor", "Select (actor)", "Logic", "baa", 'a', "sel 0 1 2"},
    // the same actor: both unset, or the same words; stock compares them one by one
    {"SameActor", "Same Actor", "Compare", "aa", 'b',
     "aq0 0|q ffffffffffffffff|qieq #0 #1|aq16 0|aq16 1|qieq #3 #4|aw8 0|i ffffffff|ieq #6 #7|aq0 1|qieq #9 #1|aw8 1|ieq #11 #7|"
     "qine #0 #9|i 00000000|ine #14 #14|ine #6 #11|aw10 0|aw10 1|ine #17 #18|aw12 0|aw12 1|ine #20 #21|i 00000001|ine #23 #14|"
     "sel #22 #15 #24|sel #19 #15 #25|sel #16 #15 #26|sel #13 #15 #27|sel #12 #5 #28|sel #10 #5 #29|sel #8 #5 #30|sel #2 #5 #31"},
    // stock's validity check of an actor: false when its gamespace or its index is all ones
    {"ActorIsSet", "Is Actor Set", "Logic", "a", 'b',
     "aq0 0|q ffffffffffffffff|qieq #0 #1|i 00000000|ine #3 #3|aw8 0|i ffffffff|ieq #5 #6|i 00000001|ine #8 #3|sel #7 #4 #9|sel #2 #4 #10"},
    // the words of an actor, for a test the compiler took apart
    {"ActorId", "Actor Id", "Convert", "a", 'q', "aq16 0"},
    {"ActorGamespace", "Actor Game Space", "Convert", "a", 'q', "aq0 0"},
    {"ActorIndex", "Actor Index", "Convert", "a", 'i', "aw8 0"},
    {"ActorIndexHigh", "Actor Index (high half)", "Convert", "a", 'i', "aw10 0"},
    {"ActorGeneration", "Actor Generation", "Convert", "a", 'i', "aw12 0"},
    // an actor named by its id alone, its other words unset: the game finds it by the id
    {"ActorFromId", "Actor from Id", "Convert", "q", 'a', "q ffffffffffffffff|i ffffffff|i 0000ffff|actor #0 #1 #2 0"},
    // the actor whose event started this thread
    {"EventSender", "Event Sender", "Events", "", 'a', "q ffffffffffffffff|i ffffffff|i 0000ffff|qthread sourceactor|actor #0 #1 #2 #3"},
    {"ConcatenateText", "Concatenate (text)", "Text", "ss", 's', "scat 0 1"},
    // `count` characters of a text from character `start` on
    {"PartOfText", "Part of Text", "Text", "sii", 's', "ssub 0 1 2"},
    // -1, 0 or 1: the sign of the first differing byte, as stock's inline text compare
    {"CompareText", "Compare (text)", "Text", "ss", 'i', "scmp 0 1"},
    {"CompareTextIgnoreCase", "Compare (text, ignore case)", "Text", "ss", 'i', "sicmp 0 1"},
    // UTF-8 characters, as stock's inline STRINGLENGTH counts them
    {"TextLength", "Length (text)", "Text", "s", 'i', "slen 0"},
    // STRINGUPPER: the first 63 bytes, a..z less 0x20, every other byte as is
    {"UppercaseText", "Uppercase (text)", "Text", "s", 's', "supper 0"},
    {"EqualSymbol", "Equal (symbol)", "Compare", "qq", 'b', "qieq 0 1"},
    {"NotEqualSymbol", "Not Equal (symbol)", "Compare", "qq", 'b', "qine 0 1"},
    {"IntegerToNumber", "Integer to Number", "Convert", "i", 'f', "i2f 0"},
    {"UnsignedIntegerToNumber", "Unsigned Integer to Number", "Convert", "i", 'f', "u2f 0"},
    {"NumberToInteger", "Number to Integer", "Convert", "f", 'i', "f2i 0"},
    {"BoolToInteger", "True/False to Integer", "Convert", "b", 'i', "b2i 0"},
    // stock tests a text for empty by its first byte
    {"TextFirstCharacter", "First Character Code (text)", "Convert", "s", 'i', "s0 0"},
    // EXECUTION_GRAPH keeps both clocks in microseconds; stock reads them as seconds this way
    {"GameTime", "Game Time (seconds)", "Time", "", 'f', "graph gametime|q2f #0|f 49742400|fdiv #1 #2"},
    {"FrameTime", "Frame Time (seconds)", "Time", "", 'f', "graph deltatime|q2f #0|f 49742400|fdiv #1 #2"},
    {"TimeSinceThreadSpawn", "Time Since Thread Spawn (seconds)", "Time", "", 'f',
     "graph gametime|qthread spawntime|qsub #0 #1|q2f #2|f 49742400|fdiv #3 #4"},
    {"TimeSinceThreadStart", "Time Since Thread Start (seconds)", "Time", "", 'f',
     "graph gametime|qthread starttime|qsub #0 #1|q2f #2|f 49742400|fdiv #3 #4"},
    // the two values stock's inlined random number hashes: the graph's seed and the thread's start time
    {"GraphSeed", "Graph Seed", "Random", "", 'i', "graph seed"},
    {"ThreadStartTime", "Thread Start Time (low bits)", "Random", "", 'i', "thread starttime"},
    // stock's for loop hands each body thread the iteration's index
    {"ForLoopIndex", "For Loop Index", "Flow", "", 'i', "thread iteratorcount"},
    // set while the script stops
    {"GraphShuttingDown", "Script Is Shutting Down", "Flow", "", 'b', "graph shuttingdown"},
    // the compiler's bounds checks compare unsigned (ja / jae / jb / jbe), so a negative index is out of range
    {"GreaterUnsignedInteger", "Greater Unsigned (integer)", "Compare", "ii", 'b', "iugt 0 1"},
    {"GreaterOrEqualUnsignedInteger", "Greater or Equal Unsigned (integer)", "Compare", "ii", 'b', "iuge 0 1"},
    {"LessUnsignedInteger", "Less Unsigned (integer)", "Compare", "ii", 'b', "iult 0 1"},
    {"LessOrEqualUnsignedInteger", "Less or Equal Unsigned (integer)", "Compare", "ii", 'b', "iule 0 1"},
};

// Evaluate Then: stock pulls an engine output and drops it (17d77f27's bc815c84 symbol evaluates Early Quit
// Penalty), so the node evaluates its first input and gives its second; one node per pair of input types.
struct ThenNode {
    std::string name, friendly, inputs, steps;
    char        result;
};

const std::vector<ThenNode>& then_nodes() {
    static const std::vector<ThenNode> nodes = [] {
        static constexpr std::pair<char, std::string_view> kTypes[] = {
            {'f', "number"}, {'i', "integer"}, {'b', "true/false"}, {'q', "symbol"}, {'s', "text"}};
        static constexpr std::string_view kIdents[] = {"Number", "Integer", "Bool", "Symbol", "Text"};
        std::vector<ThenNode> out;
        for (std::size_t d = 0; d < std::size(kTypes); ++d) {
            for (std::size_t k = 0; k < std::size(kTypes); ++k) {
                out.push_back({"Evaluate" + std::string(kIdents[d]) + "Then" + std::string(kIdents[k]),
                               "Evaluate Then (" + std::string(kTypes[d].second) + ", " + std::string(kTypes[k].second) + ")",
                               std::string{kTypes[d].first, kTypes[k].first}, "then 0 1", kTypes[k].first});
            }
        }
        return out;
    }();
    return nodes;
}

PinType pin_type_of_char(char c) {
    return c == 'f'   ? PinType::Real
           : c == 'i' ? PinType::Int
           : c == 'q' ? PinType::Symbol
           : c == 's' ? PinType::FixedText
           : c == 'a' ? PinType::Actor
                      : PinType::Bool;
}

int type_code_of(PinType t) {
    switch (t) {
        case PinType::Int:         return 0;
        case PinType::Real:        return 1;
        case PinType::Symbol:      return 2;
        case PinType::SoundSymbol: return 3;
        case PinType::Bool:        return 4;
        case PinType::Text:        return 5;
        case PinType::FixedText:   return 6;
        case PinType::Actor:       return 7;
        case PinType::Vector:      return 8;
        case PinType::Real2:       return 1;   // the engine asks for a real2 under the float type
    }
    return -1;
}

std::optional<PinType> pin_type_of_kind(VarKind k) {
    switch (k) {
        case VarKind::Int:         return PinType::Int;
        case VarKind::Real:        return PinType::Real;
        case VarKind::Flag:
        case VarKind::Bool:        return PinType::Bool;
        case VarKind::Symbol:      return PinType::Symbol;
        case VarKind::SoundSymbol: return PinType::SoundSymbol;
        case VarKind::String:      return PinType::FixedText;
        case VarKind::Actor:       return PinType::Actor;
        default:                   return std::nullopt;
    }
}

// How many numbers a vector variable's whole value carries; 0 for any other kind.
static int vector_variable_numbers(VarKind k) {
    return k == VarKind::Real3 ? 3 : k == VarKind::Real4 || k == VarKind::Rotation ? 4 : 0;
}

// A Set Variable stores a vector whole from a vector output, and a real2 whole from a literal; a Get Variable
// reads a real3, real4 or rotation whole.
std::optional<PinType> value_pin_type(NodeRole role, VarKind k) {
    if (role == NodeRole::SetVariable && k == VarKind::Real3) return PinType::Vector;
    if (role == NodeRole::SetVariable && k == VarKind::Real2) return PinType::Real2;
    if (vector_variable_numbers(k) != 0 && !lift_kind_off("pin_vector_variable")) {
        if (role == NodeRole::GetVariable && !detail::g_mutant_vector_kind_unreadable) return PinType::Vector;
        // stored whole only where Set Variable also takes the numbers one by one
        if (role == NodeRole::SetVariable && !vector_components(k).empty()) return PinType::Vector;
    }
    return pin_type_of_kind(k);
}

bool is_value_node(const NodeTypeInfo& e) {
    return e.is_expression || e.role == NodeRole::Operator || e.role == NodeRole::GetVariable;
}

const GraphVariable* find_variable(const AuthoredGraph& g, std::string_view name) {
    const auto v = std::find_if(g.variables.begin(), g.variables.end(), [&](const GraphVariable& x) { return x.name == name; });
    return v == g.variables.end() ? nullptr : &*v;
}

const GraphFunction* find_function(const AuthoredGraph& g, std::string_view name) {
    const auto f = std::find_if(g.functions.begin(), g.functions.end(), [&](const GraphFunction& x) { return x.name == name; });
    return f == g.functions.end() ? nullptr : &*f;
}

u64 function_hash(const GraphFunction& f) { return f.hash != 0 ? f.hash : static_cast<u64>(rad_hash(f.name)); }
u64 param_hash(const FunctionParamDecl& p) { return p.hash != 0 ? p.hash : static_cast<u64>(rad_hash(p.name)); }

// The port a call's argument is keyed by in the lowered graph, as codegen names it.
std::string argument_port(const FunctionParamDecl& p) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "arg.%016llx", static_cast<unsigned long long>(param_hash(p)));
    return buf;
}

std::string node_label(const AuthoredGraph& g, const NodeCatalog& c, u32 id) {
    const GraphNode* n = g.node(id);
    if (n == nullptr) return "node " + std::to_string(id);
    const NodeTypeInfo* e = c.find(n->type);
    return "'" + (e ? e->friendly : n->type) + "' (node " + std::to_string(id) + ")";
}

}  // namespace

std::string palette_label(std::string_view type) {
    return std::string(screen_friendly_name(type).value_or(friendly_name(type)));
}

int variable_type_code(VarKind k) noexcept {
    const auto t = pin_type_of_kind(k);
    return t ? type_code_of(*t) : -1;
}

PinType pin_type_of_code(int type_code) noexcept {
    switch (type_code) {
        case 0: return PinType::Int;
        case 1: return PinType::Real;
        case 2: return PinType::Symbol;
        case 3: return PinType::SoundSymbol;
        case 4: return PinType::Bool;
        case 5: return PinType::Text;
        case 6: return PinType::FixedText;
        case 8: return PinType::Vector;
        default: return PinType::Actor;
    }
}

std::string_view pin_type_name(PinType t) noexcept {
    switch (t) {
        case PinType::Int:         return "integer";
        case PinType::Real:        return "number";
        case PinType::Symbol:      return "symbol";
        case PinType::SoundSymbol: return "sound";
        case PinType::Bool:        return "true/false";
        case PinType::Text:        return "text";
        case PinType::FixedText:   return "text (63 max)";
        case PinType::Actor:       return "actor";
        case PinType::Vector:      return "vector";
        case PinType::Real2:       return "2D vector";
    }
    return {};
}

bool pin_type_accepts(PinType t, VarKind k) noexcept {
    switch (t) {
        case PinType::Int:         return k == VarKind::Int;
        case PinType::Real:        return k == VarKind::Real;
        case PinType::Symbol:      return k == VarKind::Symbol;
        case PinType::SoundSymbol: return k == VarKind::SoundSymbol;
        case PinType::Bool:        return k == VarKind::Bool || k == VarKind::Flag;
        case PinType::Text:
        case PinType::FixedText:   return k == VarKind::String;
        case PinType::Actor:       return k == VarKind::Actor;
        case PinType::Vector:      return false;   // only an expression's vector output feeds one
        case PinType::Real2:       return false;   // no variable holds one; a literal sets it
    }
    return false;
}

namespace {

// An expression's number outputs <b>.x, <b>.y and <b>.z are also one vector output <b>; so are four with <b>.w.
void add_vector_outputs(std::vector<CatalogPort>& ports) {
    const auto has_output = [&](const std::string& name, bool number) {
        return std::any_of(ports.begin(), ports.end(), [&](const CatalogPort& p) {
            return p.output && p.name == name && (!number || p.type == PinType::Real);
        });
    };
    std::vector<CatalogPort> vectors;
    for (const CatalogPort& p : ports) {
        if (!p.output || p.type != PinType::Real || !p.name.ends_with(".x")) continue;
        const std::string base = p.name.substr(0, p.name.size() - 2);
        const bool four = !lift_kind_off("pin_vector4_input") && has_output(base + ".w", true);
        if (has_output(base + ".y", true) && has_output(base + ".z", true) && (four || !has_output(base + ".w", false)) &&
            !has_output(base, false)) {
            vectors.push_back({base, type_code_of(PinType::Vector), PinType::Vector, true});
        } else if (has_output(base + ".y", true) && !has_output(base + ".z", false) && !has_output(base + ".w", false) &&
                   !has_output(base, false)) {
            vectors.push_back({base, type_code_of(PinType::Real2), PinType::Real2, true});
        }
    }
    ports.insert(ports.end(), vectors.begin(), vectors.end());
}

// What the catalogue measured of one expression class's engine `Get` (EXPRESSION_*.tsv).
struct GetFacts {
    bool                             read{};      // a body was read: GET_READ and not GET_REFUSED
    std::vector<u64>                 keys;        // the input hashes it dispatches on, in order
    std::vector<TypeSchema::Input>   members;     // the member behind each, where every DLL agrees
};

std::map<std::string, GetFacts> read_get_facts(const std::filesystem::path& dir) {
    std::map<std::string, GetFacts> facts;
    bool opened = false;
    for (const auto& r : read_tsv(dir / "EXPRESSION_GET_READ.tsv", opened)) {
        if (r.size() >= 2 && r[0] != "class") facts[r[0]].read = true;
    }
    for (const auto& r : read_tsv(dir / "EXPRESSION_GET_REFUSED.tsv", opened)) {
        if (r.size() >= 1 && r[0] != "class") facts[r[0]].read = false;
    }
    for (const auto& r : read_tsv(dir / "EXPRESSION_GET_DISPATCH.tsv", opened)) {
        if (r.size() < 4 || r[0] == "class") continue;
        if (const auto hash = parse_hex(r[3])) facts[r[0]].keys.push_back(*hash);
    }
    for (const auto& r : read_tsv(dir / "EXPRESSION_INPUTS.tsv", opened)) {
        if (r.size() < 9 || r[0] == "class" || r[8] != "1") continue;
        const auto hash = parse_hex(r[1]);
        if (!hash) continue;
        facts[r[0]].members.push_back({*hash, r[6], std::atoi(r[2].c_str()), static_cast<u32>(std::atoi(r[5].c_str()))});
    }
    return facts;
}

// A Get input's pin: a member answered under the float type with a real2's width is a 2D vector.
bool is_vector_input(const TypeSchema::Input& m) {
    if (m.valtype != 1) return false;
    if (m.size == 12) return !lift_kind_off("pin_vector_input");
    return m.size == 16 && (!lift_kind_off("pin_vector4_input") || detail::g_mutant_vector_pin_any_width);
}

PinType input_pin_type(const TypeSchema::Input& m) {
    if (is_vector_input(m)) return PinType::Vector;
    return m.valtype == 1 && m.size == 8 ? PinType::Real2 : pin_type_of_code(m.valtype);
}

// Why an expression class cannot be authored, before the sweep's verdict; empty when it can.
std::string expression_refusal(const NodeTypeInfo& e, const GetFacts* get) {
    if (get == nullptr || !get->read) {
        return "'" + e.friendly + "' is evaluated by the game engine, and the engine code that asks for its inputs "
               "was never read from the game, so this editor cannot fill them. It cannot be compiled.";
    }
    if (e.bind_class.empty()) {
        return "'" + e.friendly + "' has no binding schema in the game's script modules, so it cannot be compiled.";
    }
    for (const CatalogPort& p : e.ports) {
        if (p.type == PinType::Vector) continue;   // the editor's own grouping of number outputs
        if (p.type_code < kMinTypeCode || p.type_code > kMaxTypeCode) {
            return "'" + e.friendly + "' has a port ('" + p.name + "') of a type the engine does not bind.";
        }
    }
    for (const u64 key : get->keys) {
        const auto m = std::find_if(get->members.begin(), get->members.end(), [&](const TypeSchema::Input& i) { return i.hash == key; });
        if (m == get->members.end() || m->valtype < kMinTypeCode || m->valtype > kMaxTypeCode || m->size == 0 || m->size > 64) {
            return "'" + e.friendly + "' has an input this editor does not know the kind of, so it cannot fill it.";
        }
        if (m->valtype == 1 && m->size != 4 && m->size != 8 && !is_vector_input(*m)) {
            return "'" + e.friendly + "' asks the engine for a " + std::to_string(m->size) + "-byte vector input ('" +
                   m->member + "'), which this editor has no pin for yet.";
        }
    }
    return {};
}

}  // namespace

Result<NodeCatalog> NodeCatalog::load(const std::filesystem::path& dir, const std::filesystem::path& exit_pins,
                                      ExpressionSweep sweep, HelperLedgerUse helpers) {
    bool opened_types = false, opened_bind = false, opened_ports = false, opened_exits = false;
    const auto types = read_tsv(dir / "SCRIPT_TYPE_CATALOG.tsv", opened_types);
    const auto bind = read_tsv(dir / "DLL_BIND_TYPES.tsv", opened_bind);
    const auto ports = read_tsv(dir / "DLL_BIND_PORTS.tsv", opened_ports);
    const auto exits = read_tsv(exit_pins, opened_exits);
    if (!opened_types || !opened_bind || !opened_ports || !opened_exits) {
        return std::vector{blocking("SCR.GRAPH.CATALOG_MISSING",
                                    "The script node catalogue could not be read from " + echo::path_utf8(dir) + " and " +
                                        echo::path_utf8(exit_pins) + "; the editor installation is incomplete.")};
    }

    NodeCatalog c;
    for (const auto& r : bind) {
        if (r.size() < 2 || r[0] == "class") continue;
        const auto hash = parse_hex(r[1]);
        if (!hash) continue;
        TypeSchema s;
        s.typehash = *hash;
        c.schema_[r[0]] = std::move(s);
    }
    std::map<std::string, std::vector<std::pair<int, PortSpec>>> staged;
    for (const auto& r : ports) {
        if (r.size() < 6 || r[0] == "class" || c.schema_.count(r[0]) == 0) continue;
        staged[r[0]].push_back({std::atoi(r[5].c_str()), PortSpec{r[1], std::atoi(r[2].c_str())}});
    }
    for (auto& [cls, list] : staged) {
        std::stable_sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& p : list) c.schema_[cls].ports.push_back(std::move(p.second));
    }
    // A node class the shipped PDBs declare (`<CLASS>::<port>_offset`) that no DLL binds: stock emits its
    // struct and Execute and never Binds it, so its statics stay zero (INCLUDENODE, the include marker).
    // The PDB carries no port type; the one such port holds the 8-byte asset id stock stores, a code-2 symbol.
    std::map<std::string, TypeSchema> unbound;
    bool opened_pdb = false;
    for (const auto& r : read_tsv(dir / "PDB_PORT_OFFSETS.tsv", opened_pdb)) {
        if (r.size() < 2 || r[0] == "class" || r[0].ends_with("EXPRESSION") || c.schema_.count(r[0]) != 0) continue;
        TypeSchema& s = unbound[r[0]];
        s.unbound = true;
        if (std::none_of(s.ports.begin(), s.ports.end(), [&](const PortSpec& p) { return p.name == r[1]; })) s.ports.push_back({r[1], 2});
    }
    // Per class and ordinal, the name hash stock scripts use most.
    std::map<std::string, std::map<u32, std::pair<u64, u64>>> exit_by_class;
    for (const auto& r : exits) {
        if (r.size() < 4 || r[0] == "class") continue;
        const auto hash = parse_hex(r[2]);
        if (!hash) continue;
        const u32 ordinal = static_cast<u32>(std::strtoul(r[1].c_str(), nullptr, 10));
        const u64 uses = std::strtoull(r[3].c_str(), nullptr, 10);
        auto& slot = exit_by_class[r[0]][ordinal];
        if (uses > slot.second) slot = {*hash, uses};
    }

    const auto intrinsic = [&](NodeRole role, std::string_view name, std::string friendly, std::string category) -> NodeTypeInfo& {
        NodeTypeInfo& e = c.entries_.emplace_back();
        e.role = role;
        e.name = std::string(name);
        e.friendly = std::move(friendly);
        e.category = std::move(category);
        return e;
    };
    NodeTypeInfo& start = intrinsic(NodeRole::OnStart, kOnStartType, "On Start", "Events");
    start.is_flow = true;
    start.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& initialize = intrinsic(NodeRole::OnInitialize, kOnInitializeType, "On Initialize", "Events");
    initialize.is_flow = true;
    initialize.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& on_run = intrinsic(NodeRole::OnRun, kOnRunType, "On Run", "Events");
    on_run.is_flow = true;
    on_run.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& on_checkpoint = intrinsic(NodeRole::OnCheckpoint, kOnCheckpointType, "On Checkpoint", "Events");
    on_checkpoint.is_flow = true;
    on_checkpoint.ports.push_back({"checkpoint", 2, PinType::Symbol});   // a set value: the checkpoint's name
    on_checkpoint.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& custom_step = intrinsic(NodeRole::CustomStep, kCustomStepType, "Custom Step", "Flow");
    custom_step.exits.push_back({0, kDefaultExitHash});
    custom_step.unsupported = "A step made of single lines can't be exported yet.";
    NodeTypeInfo& on_event = intrinsic(NodeRole::OnEvent, kOnEventType, "On Event", "Events");
    on_event.is_flow = true;
    on_event.ports.push_back({"event", 2, PinType::Symbol});
    on_event.ports.push_back({"actor", 2, PinType::Actor});   // optional: only events this actor sends
    on_event.ports.push_back({"component", 2, PinType::Symbol});   // optional: only events this component sends
    on_event.ports.push_back({"limit", 0, PinType::Int});   // optional: how many of its threads may run at once (1)
    on_event.ports.push_back({"once", 0, PinType::Bool});   // optional: `limit` counts every thread it ever starts, not the running ones
    on_event.ports.push_back({"shouldexecute", 4, PinType::Bool});   // optional: the thread runs only while this is true
    on_event.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& send = intrinsic(NodeRole::SendEvent, kSendEventType, "Send Event", "Events");
    send.ports.push_back({"event", 2, PinType::Symbol});
    send.ports.push_back({"actor", 2, PinType::Actor});        // optional: the event is sent as from this actor
    send.ports.push_back({"component", 2, PinType::Symbol});   // optional: ...and this component
    send.ports.push_back({"userdata", 2, PinType::Symbol});    // optional: the event's user data
    send.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& branch = intrinsic(NodeRole::Branch, kBranchType, "Branch", "Flow");
    branch.ports.push_back({"condition", 4, PinType::Bool});
    branch.ports.push_back({"negate", 4, PinType::Bool});   // a set value: true takes the other exit
    branch.exits.push_back({0, kBranchTrueHash});
    branch.exits.push_back({1, kBranchFalseHash});
    intrinsic(NodeRole::PassThrough, kPassThroughType, "Pass Through", "Flow").exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& wait_until = intrinsic(NodeRole::WaitUntil, kWaitUntilType, "Wait Until", "Flow");
    wait_until.ports.push_back({"condition", 4, PinType::Bool});
    wait_until.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& loop = intrinsic(NodeRole::While, kWhileType, "While", "Flow");
    loop.ports.push_back({"condition", 4, PinType::Bool});
    loop.exits.push_back({0, kWhileBodyHash});
    loop.exits.push_back({1, kWhileDoneHash});
    NodeTypeInfo& repeat = intrinsic(NodeRole::Repeat, kRepeatType, "Repeat", "Flow");
    repeat.ports.push_back({"value", 0, PinType::Int});   // how many times; left unset it repeats until its thread ends
    repeat.exits.push_back({0, kWhileBodyHash});
    repeat.exits.push_back({1, kWhileDoneHash});
    NodeTypeInfo& for_loop = intrinsic(NodeRole::ForLoop, kForLoopType, "For Loop", "Flow");
    for_loop.ports.push_back({"count", 0, PinType::Int});
    for_loop.exits.push_back({0, kForLoopBodyHash});
    for_loop.exits.push_back({1, kForLoopDoneHash});
    NodeTypeInfo& toggle = intrinsic(NodeRole::Toggle, kToggleType, "Toggle", "Flow");
    toggle.exits.push_back({0, kToggleFirstExitHash});
    toggle.exits.push_back({1, kToggleSecondExitHash});
    NodeTypeInfo& limit = intrinsic(NodeRole::Limit, kLimitType, "Limit", "Flow");
    limit.ports.push_back({"count", 0, PinType::Int});   // a set value: how many runs leave by the first exit
    limit.exits.push_back({0, kDefaultExitHash});
    limit.exits.push_back({1, kWhileDoneHash});
    NodeTypeInfo& shuffle = intrinsic(NodeRole::Shuffle, kShuffleType, "Shuffle", "Flow");
    shuffle.ports.push_back({"outputs", 0, PinType::Int});      // a set value: how many exits it deals (its exits)
    shuffle.ports.push_back({"reshuffle", 4, PinType::Bool});   // a set value: deal anew each time it starts over
    shuffle.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& random = intrinsic(NodeRole::Random, kRandomType, "Random", "Flow");
    random.ports.push_back({"outputs", 0, PinType::Int});   // a set value: how many exits it draws from (its exits)
    random.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& wait_event = intrinsic(NodeRole::WaitEvent, kWaitEventType, "Wait for Event", "Events");
    wait_event.ports.push_back({"event", 2, PinType::Symbol});
    wait_event.ports.push_back({"actor", 2, PinType::Actor});   // optional: only events this actor sends
    wait_event.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& join = intrinsic(NodeRole::Join, kJoinType, "Join", "Flow");
    join.ports.push_back({"count", 0, PinType::Int});
    join.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& fork = intrinsic(NodeRole::Fork, kForkType, "Fork", "Flow");
    fork.exits.push_back({0, kDefaultExitHash});
    fork.exits.push_back({1, kForkSecondExitHash});
    NodeTypeInfo& switch_node = intrinsic(NodeRole::Switch, kSwitchType, "Switch", "Flow");
    switch_node.ports.push_back({"value", 2, PinType::Symbol});
    switch_node.exits.push_back({0, kDefaultExitHash});
    // FLOW_EXIT returns pin 0: unlinked, the thread ends; stock also routes that pin onward (46 nodes).
    intrinsic(NodeRole::End, kEndType, "End", "Flow").exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& function_entry = intrinsic(NodeRole::FunctionEntry, kFunctionEntryType, "Function", "Functions");
    function_entry.exits.push_back({0, kDefaultExitHash});
    function_entry.exits.push_back({1, kFunctionEntrySecondExitHash});
    intrinsic(NodeRole::CallFunction, kCallFunctionType, "Call Function", "Functions").exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& external = intrinsic(NodeRole::CallExternal, kCallExternalType, "Call External Function", "Functions");
    external.ports.push_back({"actor", 2, PinType::Actor});
    external.ports.push_back({"function", 2, PinType::Symbol});
    external.ports.push_back({"wait", 4, PinType::Bool});
    external.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& play = intrinsic(NodeRole::PlayTimeline, kPlayTimelineType, "Play Timeline", "Flow");
    play.exits.push_back({0, kDefaultExitHash});
    play.exits.push_back({1, kPlayTimelineSecondExitHash});
    intrinsic(NodeRole::SetVariable, kSetVariableType, "Set Variable", "Variables").exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& set_by_name = intrinsic(NodeRole::SetVariableByName, kSetVariableByNameType, "Set Variable By Name", "Variables");
    set_by_name.ports.push_back({"name", 2, PinType::Symbol});
    set_by_name.ports.push_back({"value", 4, PinType::Bool});   // a set value only
    set_by_name.exits.push_back({0, kDefaultExitHash});
    NodeTypeInfo& set_output = intrinsic(NodeRole::SetParam, kSetFunctionOutputType, "Set Function Output", "Functions");
    set_output.ports.push_back({"value", type_code_of(PinType::FixedText), PinType::FixedText});
    set_output.exits.push_back({0, kDefaultExitHash});
    for (const ScalarFunctionOutput& s : kScalarFunctionOutputs) {
        NodeTypeInfo& e = intrinsic(NodeRole::SetParam, s.node_type, std::string(s.friendly), "Functions");
        e.ports.push_back({"value", type_code_of(s.type), s.type});
        e.exits.push_back({0, kDefaultExitHash});
    }
    for (const VectorFunctionOutput& v : kVectorFunctionOutputs) {
        NodeTypeInfo& e = intrinsic(NodeRole::SetParam, v.node_type, std::string(v.friendly), "Functions");
        for (const char axis : vector_components(v.kind)) e.ports.push_back({std::string("value.") + axis, type_code_of(PinType::Real), PinType::Real});
        e.exits.push_back({0, kDefaultExitHash});
    }
    intrinsic(NodeRole::GetVariable, kGetVariableType, "Get Variable", "Variables");
    const auto add_operator = [&](const std::string& name, const std::string& friendly, const std::string& category,
                                  std::string_view in, char result, std::string_view steps) {
        NodeTypeInfo& e = intrinsic(NodeRole::Operator, name, friendly, category);
        static constexpr const char* kTwo[] = {"a", "b"};
        static constexpr const char* kThen[] = {"evaluate", "value"};
        static constexpr const char* kSelect[] = {"condition", "if true", "if false"};
        static constexpr const char* kLerp[] = {"start", "end", "blend"};
        const char* const* two = steps.starts_with("then ") ? kThen : kTwo;
        static constexpr const char* kPart[] = {"text", "start", "length"};
        const char* const* three = steps.starts_with("flerp ") ? kLerp : steps.starts_with("ssub ") ? kPart : kSelect;
        for (std::size_t i = 0; i < in.size(); ++i) {
            const std::string port = in.size() == 1 ? "value" : in.size() == 3 ? three[i] : two[i];
            const PinType t = pin_type_of_char(in[i]);
            e.ports.push_back({port, type_code_of(t), t});
        }
        const PinType r = pin_type_of_char(result);
        e.ports.push_back({"result", type_code_of(r), r, true});
        e.result = result;
        for (;;) {
            const std::size_t bar = steps.find('|');
            e.steps.emplace_back(steps.substr(0, bar));
            if (bar == std::string_view::npos) break;
            steps.remove_prefix(bar + 1);
        }
    };
    for (const OperatorDef& d : kOperatorNodes) add_operator(d.name, d.friendly, d.category, d.inputs, d.result, d.steps);
    for (const ThenNode& d : then_nodes()) add_operator(d.name, d.friendly, "Logic/Evaluate Then", d.inputs, d.result, d.steps);

    const std::map<std::string, GetFacts> get_facts = read_get_facts(dir);
    for (const auto& [cls, facts] : get_facts)
        for (const TypeSchema::Input& in : facts.members) c.expression_inputs_.insert(cls + "|" + in.member);
    // class -> verdict; absent = never swept
    std::map<std::string, std::string> swept;
    bool opened_sweep = false;
    const std::filesystem::path sweep_file = exit_pins.parent_path() / kExpressionSweepFile;
    for (const auto& r : read_tsv(sweep_file, opened_sweep)) {
        if (r.size() >= 6 && r[0] != "class") swept[r[0]] = r[5];
    }
    if (!opened_sweep && sweep == ExpressionSweep::Required) {
        return std::vector{blocking("SCR.GRAPH.CATALOG_MISSING",
                                    "The engine value sweep could not be read from " + echo::path_utf8(sweep_file) +
                                        "; the editor installation is incomplete.")};
    }
    struct TypeRow {
        std::vector<std::string> cells;   // name, hash, kind
        std::string alias_of;
    };
    std::vector<TypeRow> rows;
    std::map<u64, const std::vector<std::string>*> registered_by_hash;
    std::set<std::string> registered_classes;
    for (const auto& r : types) {
        if (r.size() < 3 || r[0] == "name") continue;
        rows.push_back({r, {}});
        registered_classes.insert(upper(r[0]));
        if (const auto h = parse_hex(r[1]); h && *h != 0) registered_by_hash.emplace(*h, &r);
    }
    for (const auto& r : bind) {
        if (r.size() < 2 || r[0] == "class" || registered_classes.count(r[0]) != 0) continue;
        const auto h = parse_hex(r[1]);
        const auto sibling = h ? registered_by_hash.find(*h) : registered_by_hash.end();
        if (sibling == registered_by_hash.end()) {
            // A class a DLL binds under no registered hash is still a game class: listed, and refused at export.
            rows.push_back({{r[0], r[1], r[0].ends_with("EXPRESSION") ? "expression" : "node"}, {}});
            continue;
        }
        const std::vector<std::string>& s = *sibling->second;
        rows.push_back({{alias_name(r[0], s[0]), s[1], s[2]}, s[0]});
    }
    for (auto& [cls, s] : unbound) {
        if (registered_classes.count(cls) != 0) continue;
        rows.push_back({{cls, "0", "node"}, {}});
        c.schema_.emplace(cls, std::move(s));
    }
    for (const auto& [r, alias_of] : rows) {
        NodeTypeInfo e;
        e.name = r[0];
        e.alias_of = alias_of;
        e.friendly = palette_label(e.name);
        e.typehash = parse_hex(r[1]).value_or(0);
        e.is_expression = r[2] == "expression";
        const std::string cls = upper(e.name);
        const auto schema = c.schema_.find(cls);
        if (schema != c.schema_.end()) {
            e.bind_class = cls;
            for (const PortSpec& p : schema->second.ports) {
                e.ports.push_back({p.name, p.type_code, pin_type_of_code(p.type_code), e.is_expression});
            }
            if (e.is_expression) add_vector_outputs(e.ports);
        }
        if (!e.is_expression) {
            const auto measured = exit_by_class.find(cls);
            if (measured != exit_by_class.end()) {
                for (const auto& [ordinal, hash] : measured->second) e.exits.push_back({ordinal, hash.first});
            } else {
                e.exits.push_back({0, kDefaultExitHash});
            }
        }
        if (e.is_expression) {
            const auto get = get_facts.find(cls);
            const GetFacts* facts = get == get_facts.end() ? nullptr : &get->second;
            if (facts != nullptr && facts->read && !e.bind_class.empty()) {
                TypeSchema& s = c.schema_[cls];
                s.is_expression = true;
                s.get_inputs = facts->keys;
                s.input_members = facts->members;
                for (const u64 key : facts->keys) {
                    for (const TypeSchema::Input& m : facts->members) {
                        if (m.hash != key) continue;
                        e.ports.push_back({m.member, m.valtype, input_pin_type(m), false});
                        if (!is_vector_input(m)) continue;
                        // a constant vector is typed as its numbers, one port each beside the whole-vector pin
                        for (const char axis : std::string_view("xyzw").substr(0, m.size / 4)) {
                            e.ports.push_back({m.member + '.' + axis, type_code_of(PinType::Real), PinType::Real, false});
                        }
                    }
                }
            }
            e.unsupported = expression_refusal(e, facts);
            if (e.unsupported.empty() && sweep == ExpressionSweep::Required) {
                const auto verdict = swept.find(e.name);
                if (verdict == swept.end() || verdict->second != "pass") {
                    e.unsupported = "'" + e.friendly + "' has not passed the offline load check of engine values (" +
                                    (verdict == swept.end() ? std::string("never swept") : verdict->second) +
                                    " in data/scripts/expression_sweep.tsv), so a module using it could fail to load in game.";
                }
            }
        } else if (e.bind_class.empty()) {
            e.unsupported = "'" + e.friendly + "' has no binding schema in the game's script modules, so it cannot be "
                            "compiled yet.";
        } else {
            for (const CatalogPort& p : e.ports) {
                if (p.type == PinType::Vector) continue;
                if (p.type_code < kMinTypeCode || p.type_code > kMaxTypeCode) {
                    e.unsupported = "'" + e.friendly + "' has a port ('" + p.name + "') of a type the engine does not bind.";
                    break;
                }
            }
        }
        if (e.unsupported.empty() && e.typehash == 0 && !(schema != c.schema_.end() && schema->second.unbound)) {
            e.unsupported = "'" + e.friendly + "' is bound by the game's script modules but registered under no type hash, so a "
                            "module cannot name it yet.";
        }
        if (e.name == detail::g_mutant_refuse_type) e.unsupported = "'" + e.friendly + "' is refused by the must-fail lever.";
        for (const ServerInput& in : kServerInputs) {
            if (in.node == e.name) e.ports.push_back({std::string(in.port), type_code_of(in.type), in.type, false});
        }
        c.entries_.push_back(std::move(e));
    }
    // A helper class a script DLL compiles in and runs itself (REALVAR, STRINGCONCAT, R15HYPERLINKSEXPRESSION) has no
    // engine type and no Bind. Script nodes are never restricted: it is placeable all the same, its ports the
    // shipped modules' own PDB members, and export refuses it.
    std::set<std::string> listed;
    for (const NodeTypeInfo& e : c.entries_) listed.insert(upper(e.name));
    std::map<std::string, std::size_t> module_entry;
    bool opened_module_classes = false;
    for (const auto& r : read_tsv(dir / "MODULE_CLASS_PORTS.tsv", opened_module_classes)) {
        if (r.size() < 8 || r[0] == "class" || listed.count(r[0]) != 0) continue;
        const auto [at, fresh] = module_entry.try_emplace(r[0], c.entries_.size());
        if (fresh) {
            NodeTypeInfo& e = c.entries_.emplace_back();
            e.name = r[0];
            e.module_class = r[0];
            e.friendly = palette_label(e.name);
            e.is_expression = r[1] == "expression";
            if (!e.is_expression) {
                const auto measured = exit_by_class.find(e.name);
                if (measured == exit_by_class.end()) e.exits.push_back({0, kDefaultExitHash});
                else for (const auto& [ordinal, hash] : measured->second) e.exits.push_back({ordinal, hash.first});
            }
            e.unsupported = "'" + e.friendly + "' is a helper class the game's script modules define and run themselves; the "
                            "engine has no such type, so this editor cannot compile it yet. Its ports are the shipped "
                            "scripts' own members; a direction no stock wire shows follows the member's name or the class's kind.";
            if (e.name == detail::g_mutant_refuse_type) e.unsupported = "'" + e.friendly + "' is refused by the must-fail lever.";
        }
        if (r[2].empty()) continue;
        const int code = std::atoi(r[6].c_str());
        c.entries_[at->second].ports.push_back({r[2], code, pin_type_of_code(code), r[7] == "1"});
    }
    // A class with a HELPER_CLASSES.tsv row becomes that row's Operator entry (4.4); its placeholder's ports, from
    // MODULE_CLASS_PORTS, give the direction table.
    std::vector<Diagnostic> helper_warnings;
    if (!lift_kind_off("helper_table")) {
        const Result<HelperTable> table = load_helper_table(dir);
        if (!table.ok()) return std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end());
        const Result<HelperLedger> ledger = load_helper_ledger(dir);
        helper_warnings.assign(ledger.diagnostics().begin(), ledger.diagnostics().end());
        const auto helper_error = [&](const HelperClass& row, const std::string& why) {
            return std::vector{blocking("SCR.GRAPH.CATALOG_MISSING", echo::path_utf8(dir / kHelperClassesFile) + ", " + row.cls + ": " + why + ".")};
        };
        std::set<std::string> described;
        for (const HelperClass& row : table.value().rows) {
            if (row.kind == HelperKind::Routine) continue;   // checked against the lifter's own routine, never an entry
            const auto at = module_entry.find(row.cls);
            if (at == module_entry.end()) return helper_error(row, "an engine type, not a helper class the modules define");
            if (!described.insert(row.cls).second) return helper_error(row, "a second row that would be its palette entry");
            const NodeTypeInfo* alias = nullptr;
            for (const NodeTypeInfo& e : c.entries_) {
                if (e.role != NodeRole::Operator || !e.module_class.empty()) continue;
                if (e.name == row.alias) alias = &e;
                if (row.templ && e.steps == row.steps) return helper_error(row, "its template steps equal the operator node '" + e.name + "'");
            }
            if (!row.alias.empty() && (alias == nullptr || alias->steps != row.steps || row.outputs.size() != 1)) {
                return helper_error(row, "its alias '" + row.alias + "' is not an operator node with the same steps and one output");
            }
            NodeTypeInfo& slot = c.entries_[at->second];
            for (const CatalogPort& p : slot.ports) {
                const bool output = std::any_of(row.outputs.begin(), row.outputs.end(), [&](const HelperOutput& o) { return o.member == p.name; });
                const bool input = std::any_of(row.inputs.begin(), row.inputs.end(), [&](const HelperPort& i) { return i.member == p.name; });
                // an in-out member keeps the direction MODULE_CLASS_PORTS gives it, so it is not turned
                if (p.output ? !output : !input) c.helper_directions_.push_back({row.cls, p.name, output});
            }
            if (row.templ) c.helper_templates_.insert(row.cls);
            const bool ungated = helpers == HelperLedgerUse::ExecCheck && is_checked(row) &&
                                 (detail::helper_exec_check_granted() || detail::g_mutant_exec_check_granted);
            std::string unsupported = ungated ? std::string() : helper_refusal(row, ledger.value());
            if (row.cls == detail::g_mutant_refuse_type) unsupported = "'" + row.friendly + "' is refused by the must-fail lever.";
            slot = make_helper_entry(row, std::move(unsupported));
        }
    }
    if (!detail::g_mutant_drop_type.empty()) {
        std::erase_if(c.entries_, [](const NodeTypeInfo& e) { return upper(e.name) == upper(detail::g_mutant_drop_type); });
    }
    if (const std::string& plant = detail::g_mutant_plant_fault; !plant.empty()) {
        const std::size_t colon = plant.find(':');
        const std::string cls = upper(plant.substr(0, colon)), fault = colon == std::string::npos ? "" : plant.substr(colon + 1);
        for (NodeTypeInfo& e : c.entries_) {
            if (upper(e.name) != cls) continue;
            if (fault == "kind") e.role = NodeRole::Bind;
            else if (fault == "exit") e.exits.push_back({static_cast<u32>(e.exits.size()), 1});
            else if (fault == "output" && !e.ports.empty()) e.ports.pop_back();
        }
    }
    bool opened_events = false;
    const std::filesystem::path events_file = exit_pins.parent_path() / "script_events.tsv";
    for (const auto& r : read_tsv(events_file, opened_events)) {
        if (r.size() < 4 || r[0] == "event") continue;
        const auto hash = parse_hex(r[0]);
        if (!hash) continue;
        c.events_.push_back({*hash, static_cast<u32>(std::strtoul(r[1].c_str(), nullptr, 10)),
                             static_cast<u32>(std::strtoul(r[2].c_str(), nullptr, 10)),
                             static_cast<u32>(std::strtoul(r[3].c_str(), nullptr, 10))});
    }
    if (!opened_events) {
        return std::vector{blocking("SCR.GRAPH.CATALOG_MISSING", "The stock script events could not be read from " +
                                                                     echo::path_utf8(events_file) + "; the editor installation is incomplete.")};
    }
    for (std::size_t i = 0; i < c.entries_.size(); ++i) c.by_name_.emplace(c.entries_[i].name, i);
    Result<NodeCatalog> out(std::move(c));
    for (Diagnostic& d : helper_warnings) out.add(std::move(d));
    return out;
}

bool placeable(const NodeTypeInfo& e) {
    if (e.name == kRawType) return false;
    return !detail::g_mutant_hide_aliases || e.alias_of.empty();
}

const NodeTypeInfo* NodeCatalog::find(std::string_view name) const noexcept {
    const auto it = by_name_.find(name);
    return it == by_name_.end() ? nullptr : &entries_[it->second];
}

namespace {

// The nodes a first graph reaches for. Among equally good matches these list first, so "print"
// offers Debug Print (a step that logs) before Print Int (an expression that formats a number).
constexpr std::array<std::string_view, 11> kCommonNodes = {
    kOnStartType, kOnEventType, kSendEventType, kBranchType, kSetVariableType, kGetVariableType,
    "DelayNode", "DebugPrintNode", "TeleportNode", "EnableActorNode", "PlaySoundNode"};

// The node's place in kCommonNodes; past the end for every other node.
std::size_t common_rank(std::string_view name) {
    return static_cast<std::size_t>(std::find(kCommonNodes.begin(), kCommonNodes.end(), name) - kCommonNodes.begin());
}

std::vector<std::string_view> words_of(std::string_view text) {
    std::vector<std::string_view> out;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t space = std::min(text.find(' ', at), text.size());
        if (space > at) out.push_back(text.substr(at, space - at));
        at = space + 1;
    }
    return out;
}

enum MatchTier : int { kNoMatch = -1, kFuzzy, kSubstring, kWordPrefix, kWholeWords, kExact };

// How well `query` names an entry, and for a fuzzy match how far apart its letters fall.
std::pair<MatchTier, std::size_t> match(std::string_view query, std::span<const std::string_view> query_words,
                                        std::string_view friendly, std::string_view name) {
    if (friendly == query) return {kExact, 0};
    const std::vector<std::string_view> words = words_of(friendly);
    const auto every_word = [&](auto matches) {
        return std::all_of(query_words.begin(), query_words.end(), [&](std::string_view q) {
            return std::any_of(words.begin(), words.end(), [&](std::string_view w) { return matches(w, q); });
        });
    };
    if (every_word([](std::string_view w, std::string_view q) { return w == q; })) return {kWholeWords, 0};
    if (every_word([](std::string_view w, std::string_view q) { return w.starts_with(q); })) return {kWordPrefix, 0};
    if (friendly.find(query) != std::string_view::npos || name.find(query) != std::string_view::npos) return {kSubstring, 0};
    std::size_t at = 0, first = std::string_view::npos, last = 0;
    for (char ch : query) {
        if (ch == ' ') continue;
        const std::size_t hit = friendly.find(ch, at);
        if (hit == std::string_view::npos) return {kNoMatch, 0};
        if (first == std::string_view::npos) first = hit;
        last = hit;
        at = hit + 1;
    }
    return {kFuzzy, first == std::string_view::npos ? 0 : last - first};
}

}  // namespace

// Ranked by match tier (exact name, every word whole, every word a word prefix, substring, then
// letters in order), then nodes the editor can compile, then common nodes in kCommonNodes order, then the tighter fuzzy
// span, then the shorter and alphabetically first name. An empty query lists the compilable nodes,
// common ones first.
std::vector<const NodeTypeInfo*> NodeCatalog::search(std::string_view query, std::size_t limit) const {
    const std::string q = lower(query);
    const std::vector<std::string_view> query_words = words_of(q);
    struct Ranked {
        MatchTier           tier;
        bool                supported;
        std::size_t         common;
        std::size_t         span;
        const NodeTypeInfo* entry;
    };
    std::vector<Ranked> ranked;
    ranked.reserve(entries_.size());
    for (const NodeTypeInfo& e : entries_) {
        const bool supported = e.unsupported.empty();
        MatchTier tier = kExact;
        std::size_t span = 0;
        if (!query_words.empty()) {
            std::tie(tier, span) = match(q, query_words, lower(e.friendly), lower(e.name));
            if (tier == kNoMatch) continue;
        }
        ranked.push_back({tier, supported, common_rank(e.name), span, &e});
    }
    const auto before = [](const Ranked& a, const Ranked& b) {
        if (a.tier != b.tier) return a.tier > b.tier;
        if (a.supported != b.supported) return a.supported;
        if (a.common != b.common) return a.common < b.common;
        if (a.span != b.span) return a.span < b.span;
        if (a.entry->friendly.size() != b.entry->friendly.size()) return a.entry->friendly.size() < b.entry->friendly.size();
        return a.entry->friendly < b.entry->friendly;
    };
    const std::size_t keep = std::min(limit, ranked.size());
    std::partial_sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(keep), ranked.end(), before);
    std::vector<const NodeTypeInfo*> out;
    out.reserve(keep);
    for (std::size_t i = 0; i < keep; ++i) out.push_back(ranked[i].entry);
    return out;
}

NodeId lowered_id(const GraphNode& n) {
    if (n.raw) return n.raw->node.id;
    return n.lifted_id ? *n.lifted_id : NodeId{n.id};
}

const GraphNode* AuthoredGraph::node(u32 id) const noexcept {
    for (const GraphNode& n : nodes) {
        if (n.id == id) return &n;
    }
    return nullptr;
}

GraphNode* AuthoredGraph::node(u32 id) noexcept {
    return const_cast<GraphNode*>(static_cast<const AuthoredGraph&>(*this).node(id));
}

static u32 highest_id(const AuthoredGraph& g) {
    u32 top = 0;
    for (const GraphNode& n : g.nodes) top = std::max(top, n.id);
    for (const GraphComment& c : g.comments) top = std::max(top, c.id);
    for (const GraphReroute& r : g.reroutes) top = std::max(top, r.id);
    return top;
}

u32 AuthoredGraph::next_id() const noexcept { return std::max(highest_id(*this), stock_last_id) + 1; }

namespace {

std::string escape(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\t') out += "\\t";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out.push_back(c);
    }
    return out.empty() ? std::string("\\0") : out;
}

std::string unescape(std::string_view s) {
    if (s == "\\0") return {};
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 == s.size()) { out.push_back(s[i]); continue; }
        const char c = s[++i];
        out.push_back(c == 't' ? '\t' : c == 'n' ? '\n' : c == 'r' ? '\r' : c);
    }
    return out;
}

std::string number(float v) {
    char buf[32];
    const auto [end, ec] = std::to_chars(buf, buf + sizeof buf, v);
    return ec == std::errc{} ? std::string(buf, end) : std::string("0");
}

std::string hex(u64 v) {
    char buf[20];
    const auto [end, ec] = std::to_chars(buf, buf + sizeof buf, v, 16);
    return ec == std::errc{} ? std::string(buf, end) : std::string("0");
}

template <class T>
bool read_num(std::string_view s, T& out, int base = 10) {
    if constexpr (std::is_floating_point_v<T>) {
        const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
        return ec == std::errc{} && end == s.data() + s.size();
    } else {
        const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out, base);
        return ec == std::errc{} && end == s.data() + s.size();
    }
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    for (;;) {
        const std::size_t tab = line.find('\t', start);
        out.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
        if (tab == std::string_view::npos) break;
        start = tab + 1;
    }
    return out;
}

// Version 2 adds `order` records; a version 1 graph is read as one that records no accessor order.
constexpr std::string_view kMagic = "emk2-graph 2";
constexpr std::string_view kMagicV1 = "emk2-graph 1";

// Raw records are tab fields in a fixed order per type; put and get mirror each other.
void put(std::string& o, std::string_view s) { o += '\t'; o += escape(s); }
void put(std::string& o, u64 v) { o += '\t'; o += hex(v); }
void put(std::string& o, NodeId id) { put(o, id.raw); }

std::string hex_bytes(const std::vector<u8>& bytes) {
    std::string out;
    for (const u8 b : bytes) {
        out += "0123456789abcdef"[b >> 4];
        out += "0123456789abcdef"[b & 15];
    }
    return out;
}

bool bytes_from_hex(std::string_view s, std::vector<u8>& out) {
    if (s.size() % 2 != 0) return false;
    for (std::size_t i = 0; i < s.size(); i += 2) {
        u32 b{};
        if (!read_num(s.substr(i, 2), b, 16)) return false;
        out.push_back(static_cast<u8>(b));
    }
    return true;
}

u64 f32_bits(f32 v) { return std::bit_cast<u32>(v); }

void put(std::string& o, const ConstValue& v) { put(o, u64{v.is_rdata}); put(o, v.bits); }
void put(std::string& o, const ExitPin& p) {
    put(o, u64{p.has_ordinal}); put(o, u64{p.ordinal}); put(o, u64{p.has_name_hash}); put(o, p.name_hash);
}
void put(std::string& o, const ExecutionEdge& t) { put(o, t.from); put(o, t.pin); put(o, t.to); put(o, u64{t.pairing_arbitrary}); }
void put(std::string& o, const ReferentRef& r) {
    put(o, static_cast<u64>(r.cls)); put(o, r.name); put(o, r.var_kind ? static_cast<u64>(*r.var_kind) + 1 : u64{0});
}
void put(std::string& o, const PortRef& p) { put(o, p.node); put(o, p.port); }
// A lane offset rides in the width field's high half, so a place without one keeps its old text.
void put(std::string& o, const Place& p) {
    put(o, static_cast<u64>(p.kind)); put(o, p.bits); put(o, u64{p.width} | u64{p.at} << 32); put(o, p.referent); put(o, p.name);
    put(o, p.port);
    put(o, static_cast<u64>(p.contributors.size()));
    for (const Place& c : p.contributors) put(o, c);
}
void put(std::string& o, const DataEdge& d) { put(o, d.src); put(o, d.dst); }
void put(std::string& o, const VariablePortEdge& v) { put(o, v.referent); put(o, v.dst); }
void put(std::string& o, const VariableWriteEdge& w) { put(o, w.body); put(o, w.source); put(o, w.referent); }
void put(std::string& o, const LiteralBinding& b) { put(o, b.dst); put(o, b.value); }
void put(std::string& o, const DerivedBinding& d) {
    put(o, d.dst); put(o, static_cast<u64>(d.contributors.size()));
    for (const Place& c : d.contributors) put(o, c);
}
void put(std::string& o, const ExpressionRoot& r) { put(o, r.dst); put(o, r.body); }
void put(std::string& o, const AccessorOrder& a) {
    put(o, a.node); put(o, static_cast<u64>(a.ports.size()));
    for (const std::string& p : a.ports) put(o, p);
}
void put(std::string& o, const ScriptVariable& v) {
    put(o, v.ref); put(o, u64{v.default_value.has_value()}); put(o, v.default_value.value_or(ConstValue{}));
    if (v.id_key) put(o, *v.id_key);   // trailing, so a record written before id keys still reads
}
void put(std::string& o, const FunctionDefinition& f) {
    put(o, f.name_hash); put(o, f.start_node); put(o, u64{f.semaphore}); put(o, u64{f.concurrency_k});
    put(o, static_cast<u64>(f.accepted.size()));
    for (const u64 a : f.accepted) put(o, a);
    put(o, f.display);
    put(o, static_cast<u64>(f.params.size()));
    for (const FunctionParam& p : f.params) { put(o, p.name); put(o, static_cast<u64>(p.kind)); }
    if (f.full_k == 0 && std::ranges::none_of(f.params, &FunctionParam::actor_name)) return;
    // trailing, so a record written before these still reads
    put(o, u64{f.full_k}); put(o, f.full_start);
    for (const FunctionParam& p : f.params) put(o, u64{p.actor_name});
}
void put(std::string& o, const model::FieldValue& v) {
    put(o, static_cast<u64>(v.kind));
    put(o, static_cast<u64>(v.v.index()));
    std::visit([&](const auto& x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, f32>) {
            put(o, f32_bits(x));
        } else if constexpr (std::is_same_v<T, Vec3>) {
            put(o, f32_bits(x.x)); put(o, f32_bits(x.y)); put(o, f32_bits(x.z));
        } else if constexpr (std::is_same_v<T, Quat>) {
            put(o, f32_bits(x.x)); put(o, f32_bits(x.y)); put(o, f32_bits(x.z)); put(o, f32_bits(x.w));
        } else if constexpr (std::is_same_v<T, std::vector<u8>>) {
            put(o, hex_bytes(x));
        } else {
            put(o, static_cast<u64>(x));
        }
    }, v.v);
}
void put(std::string& o, const NodeInstance& n) {
    put(o, n.id); put(o, n.type_class); put(o, u64{n.type_hash.has_value()}); put(o, n.type_hash.value_or(0));
    put(o, u64{n.has_execute_body});
    put(o, static_cast<u64>(n.port_values.size()));
    for (const auto& [name, v] : n.port_values) { put(o, name); put(o, v); }
    put(o, static_cast<u64>(n.props.size()));
    for (const auto& [id, v] : n.props) { put(o, static_cast<u64>(id)); put(o, v); }
}

struct Fields {
    const std::vector<std::string_view>& f;
    std::size_t at{};
    bool ok{true};
    std::string_view next() {
        if (at >= f.size()) { ok = false; return {}; }
        return f[at++];
    }
};
void get(Fields& r, std::string& s) { s = unescape(r.next()); }
void get(Fields& r, u64& v) { if (!read_num(r.next(), v, 16)) r.ok = false; }
template <class T>
T get_as(Fields& r) {
    u64 v{};
    get(r, v);
    return static_cast<T>(v);
}
f32 get_f32(Fields& r) { return std::bit_cast<f32>(get_as<u32>(r)); }
void get(Fields& r, NodeId& id) { get(r, id.raw); }
void get(Fields& r, ConstValue& v) { v.is_rdata = get_as<bool>(r); get(r, v.bits); }
void get(Fields& r, ExitPin& p) {
    p.has_ordinal = get_as<bool>(r); p.ordinal = get_as<u32>(r); p.has_name_hash = get_as<bool>(r); get(r, p.name_hash);
}
void get(Fields& r, ExecutionEdge& t) { get(r, t.from); get(r, t.pin); get(r, t.to); t.pairing_arbitrary = get_as<bool>(r); }
void get(Fields& r, ReferentRef& x) {
    x.cls = get_as<ReferentClass>(r);
    get(r, x.name);
    const u64 kind = get_as<u64>(r);
    x.var_kind = kind == 0 ? std::nullopt : std::optional<VarKind>(static_cast<VarKind>(kind - 1));
}
void get(Fields& r, PortRef& p) { get(r, p.node); get(r, p.port); }
void get(Fields& r, Place& p) {
    p.kind = get_as<PlaceKind>(r); get(r, p.bits);
    const u64 width_at = get_as<u64>(r);
    p.width = static_cast<u32>(width_at);
    p.at = static_cast<u32>(width_at >> 32);
    get(r, p.referent); get(r, p.name); get(r, p.port);
    for (u64 i = 0, count = get_as<u64>(r); i < count && r.ok; ++i) get(r, p.contributors.emplace_back());
}
void get(Fields& r, DataEdge& d) { get(r, d.src); get(r, d.dst); }
void get(Fields& r, VariablePortEdge& v) { get(r, v.referent); get(r, v.dst); }
void get(Fields& r, VariableWriteEdge& w) { get(r, w.body); get(r, w.source); get(r, w.referent); }
void get(Fields& r, LiteralBinding& b) { get(r, b.dst); get(r, b.value); }
void get(Fields& r, DerivedBinding& d) {
    get(r, d.dst);
    for (u64 i = 0, count = get_as<u64>(r); i < count && r.ok; ++i) get(r, d.contributors.emplace_back());
}
void get(Fields& r, ExpressionRoot& x) { get(r, x.dst); get(r, x.body); }
void get(Fields& r, AccessorOrder& a) {
    get(r, a.node);
    for (u64 i = 0, count = get_as<u64>(r); i < count && r.ok; ++i) get(r, a.ports.emplace_back());
}
void get(Fields& r, ScriptVariable& v) {
    get(r, v.ref);
    const bool has_default = get_as<bool>(r);
    ConstValue value;
    get(r, value);
    if (has_default) v.default_value = value;
    if (r.ok && r.at < r.f.size()) v.id_key = get_as<u64>(r);
}
void get(Fields& r, FunctionDefinition& f) {
    get(r, f.name_hash); get(r, f.start_node); f.semaphore = get_as<u32>(r); f.concurrency_k = get_as<u32>(r);
    for (u64 i = 0, count = get_as<u64>(r); i < count && r.ok; ++i) f.accepted.push_back(get_as<u64>(r));
    get(r, f.display);
    for (u64 i = 0, count = get_as<u64>(r); i < count && r.ok; ++i) {
        FunctionParam p;
        get(r, p.name);
        p.kind = get_as<VarKind>(r);
        f.params.push_back(p);
    }
    if (!r.ok || r.at >= r.f.size()) return;
    f.full_k = get_as<u32>(r); get(r, f.full_start);
    for (FunctionParam& p : f.params) p.actor_name = get_as<bool>(r);
}
void get(Fields& r, model::FieldValue& v) {
    v.kind = get_as<decltype(v.kind)>(r);
    switch (get_as<u64>(r)) {
        case 0: v.v.emplace<0>(get_as<u32>(r)); break;
        case 1: v.v.emplace<1>(get_as<i32>(r)); break;
        case 2: v.v.emplace<2>(get_f32(r)); break;
        case 3: v.v.emplace<3>(get_as<u64>(r)); break;
        case 4: v.v.emplace<4>(get_as<Symbol64>(r)); break;
        case 5: {
            Vec3 x;
            x.x = get_f32(r); x.y = get_f32(r); x.z = get_f32(r);
            v.v.emplace<5>(x);
            break;
        }
        case 6: {
            Quat q;
            q.x = get_f32(r); q.y = get_f32(r); q.z = get_f32(r); q.w = get_f32(r);
            v.v.emplace<6>(q);
            break;
        }
        case 7: {
            std::string text;
            get(r, text);
            std::vector<u8> bytes;
            if (!bytes_from_hex(text, bytes)) r.ok = false;
            v.v.emplace<7>(std::move(bytes));
            break;
        }
        case 8: v.v.emplace<8>(get_as<ResourceId>(r)); break;
        default: r.ok = false;
    }
}
void get(Fields& r, NodeInstance& n) {
    get(r, n.id);
    get(r, n.type_class);
    const bool has_hash = get_as<bool>(r);
    const u64 hash = get_as<u64>(r);
    if (has_hash) n.type_hash = hash;
    n.has_execute_body = get_as<bool>(r);
    for (u64 i = 0, count = get_as<u64>(r); i < count && r.ok; ++i) {
        auto& [name, value] = n.port_values.emplace_back();
        get(r, name);
        get(r, value);
    }
    for (u64 i = 0, count = get_as<u64>(r); i < count && r.ok; ++i) {
        auto& [id, value] = n.props.emplace_back();
        id = get_as<FieldId>(r);
        get(r, value);
    }
}

template <class T>
bool read_rest(const std::vector<std::string_view>& f, std::size_t from, T& v) {
    Fields r{f, from};
    get(r, v);
    return r.ok && r.at == f.size();
}

template <class T>
void raw_record(std::string& o, std::string_view tag, u32 id, const T& v) {
    o += tag;
    o += '\t';
    o += std::to_string(id);
    put(o, v);
    o += '\n';
}

template <class T>
void graph_record(std::string& o, std::string_view tag, const T& v) {
    o += tag;
    put(o, v);
    o += '\n';
}

std::string raw_records(const GraphNode& n) {
    std::string o;
    if (!n.raw) return o;
    const RawNodeRecord& r = *n.raw;
    raw_record(o, "rnode", n.id, r.node);
    for (const auto& x : r.exits) raw_record(o, "rexit", n.id, x);
    for (const auto& x : r.literals) raw_record(o, "rlit", n.id, x);
    for (const auto& x : r.var_reads) raw_record(o, "rread", n.id, x);
    for (const auto& x : r.var_writes) raw_record(o, "rwrite", n.id, x);
    for (const auto& x : r.data_in) raw_record(o, "rdata", n.id, x);
    for (const auto& x : r.expr_roots) raw_record(o, "rexpr", n.id, x);
    for (const auto& x : r.derived) raw_record(o, "rderived", n.id, x);
    if (r.accessor_order) raw_record(o, "rorder", n.id, *r.accessor_order);
    for (const auto& x : r.reasons) raw_record(o, "rwhy", n.id, x);
    return o;
}

std::string raw_graph_records(const AuthoredGraph& g) {
    std::string o;
    for (const RawEdge& e : g.raw_edges) graph_record(o, "rawedge", e.t);
    for (const auto& f : g.raw_functions) graph_record(o, "rawfunc", f);
    for (const auto& v : g.raw_variables) graph_record(o, "rawvar", v);
    if (g.entry_order) {
        o += "entries";
        put(o, static_cast<u64>(g.entry_order->size()));
        for (const u64 id : *g.entry_order) put(o, id);
        o += '\n';
    }
    for (const auto& [key, bytes] : g.literal_pool) {
        o += "pool";
        put(o, key);
        put(o, hex_bytes(bytes));
        o += '\n';
    }
    return o;
}

enum class RawParse { NotRaw, Ok, Bad };

RawParse parse_raw_record(AuthoredGraph& g, const std::vector<std::string_view>& f) {
    const std::string_view tag = f[0];
    const auto verdict = [](bool good) { return good ? RawParse::Ok : RawParse::Bad; };
    if (tag == "rawedge") return verdict(read_rest(f, 1, g.raw_edges.emplace_back().t));
    if (tag == "rawfunc") return verdict(read_rest(f, 1, g.raw_functions.emplace_back()));
    if (tag == "rawvar") return verdict(read_rest(f, 1, g.raw_variables.emplace_back()));
    if (tag == "entries") {
        Fields r{f, 1};
        std::vector<u64> ids;
        for (u64 i = 0, count = get_as<u64>(r); i < count && r.ok; ++i) ids.push_back(get_as<u64>(r));
        g.entry_order = std::move(ids);
        return verdict(r.ok && r.at == f.size());
    }
    if (tag == "pool") {
        u64 key{};
        std::vector<u8> bytes;
        if (f.size() != 3 || !read_num(f[1], key, 16) || !bytes_from_hex(unescape(f[2]), bytes)) return RawParse::Bad;
        g.literal_pool[key] = std::move(bytes);
        return RawParse::Ok;
    }
    static constexpr std::string_view kNodeTags[] = {"rnode", "rexit", "rlit", "rread", "rwrite", "rdata", "rexpr", "rderived", "rorder", "rwhy"};
    if (std::find(std::begin(kNodeTags), std::end(kNodeTags), tag) == std::end(kNodeTags)) return RawParse::NotRaw;
    u32 id{};
    if (f.size() < 2 || !read_num(f[1], id)) return RawParse::Bad;
    GraphNode* n = g.node(id);
    if (n == nullptr || n->type != kRawType) return RawParse::Bad;
    if (tag == "rnode") {
        n->raw.emplace();
        return verdict(read_rest(f, 2, n->raw->node));
    }
    if (!n->raw) return RawParse::Bad;
    RawNodeRecord& r = *n->raw;
    const auto add = [&](auto& list) { return verdict(read_rest(f, 2, list.emplace_back())); };
    if (tag == "rexit") return add(r.exits);
    if (tag == "rlit") return add(r.literals);
    if (tag == "rread") return add(r.var_reads);
    if (tag == "rwrite") return add(r.var_writes);
    if (tag == "rdata") return add(r.data_in);
    if (tag == "rexpr") return add(r.expr_roots);
    if (tag == "rderived") return add(r.derived);
    if (tag == "rwhy") return add(r.reasons);
    r.accessor_order.emplace();
    return verdict(read_rest(f, 2, *r.accessor_order));
}

}  // namespace

// The node's props hold floats, which have no ==; its full field encoding compares every member exactly.
bool operator==(const RawNodeRecord& a, const RawNodeRecord& b) {
    std::string node_a, node_b;
    put(node_a, a.node);
    put(node_b, b.node);
    return node_a == node_b && a.exits == b.exits && a.literals == b.literals && a.var_reads == b.var_reads &&
           a.var_writes == b.var_writes && a.data_in == b.data_in && a.expr_roots == b.expr_roots && a.derived == b.derived &&
           a.accessor_order == b.accessor_order && a.reasons == b.reasons;
}

std::string serialize(const AuthoredGraph& g) {
    std::ostringstream o;
    o << kMagic << '\n';
    for (const GraphVariable& v : g.variables) {
        o << "var\t" << escape(v.name) << '\t' << var_kind_name(v.kind);
        if (v.hash != 0 || v.initial || v.id_key) o << '\t' << hex(v.hash) << '\t' << (v.initial ? hex(*v.initial) : "-");
        if (v.id_key) o << '\t' << hex(*v.id_key);
        o << '\n';
        if (v.initial_text) o << "vtext\t" << escape(v.name) << '\t' << escape(*v.initial_text) << '\n';
        if (v.initial_vector) o << "vvector\t" << escape(v.name) << '\t' << hex_bytes(*v.initial_vector) << '\n';
    }
    for (const GraphNode& n : g.nodes) {
        o << "node\t" << n.id << '\t' << escape(n.type) << '\t' << number(n.x) << '\t' << number(n.y) << '\n';
        for (const auto& [port, lit] : n.literals) {
            o << "lit\t" << n.id << '\t' << escape(port) << '\t' << static_cast<int>(lit.type) << '\t' << hex(lit.bits)
              << '\t' << (lit.empty_text && lit.text.empty() ? std::string("\\e") : escape(lit.text))
              << (lit.game_none ? "\tnone" : lit.external ? "\texternal" : "") << '\n';
        }
        if (!n.variable.empty()) o << "nvar\t" << n.id << '\t' << escape(n.variable) << '\n';
        // `delay <id> 0` marks a node told not to wait; a reader older than it refuses the line
        if (n.delayinit) o << "delay\t" << n.id << (*n.delayinit ? "" : "\t0") << '\n';
        if (n.delayinit_early) o << "delayearly\t" << n.id << '\n';
        if (n.listener) {
            o << "listener\t" << n.id << '\t' << hex(n.listener->node) << '\t' << hex(n.listener->key) << '\t' << n.listener->start << '\n';
        }
        if (n.clip) {
            o << "clip\t" << n.id << '\t' << hex(static_cast<u64>(n.clip->start_us)) << '\t' << hex(static_cast<u64>(n.clip->end_us))
              << '\t' << hex(static_cast<u64>(n.clip->length_us)) << '\t' << hex(f32_bits(n.clip->fps)) << '\n';
            for (const ClipCurve& cv : n.clip->curves) {
                o << "curve\t" << n.id << '\t' << escape(cv.port) << '\t' << hex(f32_bits(cv.lo)) << '\t' << hex(f32_bits(cv.hi));
                for (const CurveKey& k : cv.keys) {
                    o << '\t' << hex(f32_bits(k.frame)) << ',' << hex(f32_bits(k.value)) << ',' << hex(f32_bits(k.in_frame)) << ','
                      << hex(f32_bits(k.in_value)) << ',' << hex(f32_bits(k.out_frame)) << ',' << hex(f32_bits(k.out_value));
                }
                o << '\n';
            }
        }
        for (const CatalogExit& x : n.exits) o << "exit\t" << n.id << '\t' << x.ordinal << '\t' << hex(x.name_hash) << '\n';
        for (const u32 x : n.open_exits) o << "open\t" << n.id << '\t' << x << '\n';
        if (n.lifted_id) o << "liftedid\t" << n.id << '\t' << hex(n.lifted_id->raw) << '\n';
        o << raw_records(n);
    }
    for (const ExecLink& l : g.links) o << "link\t" << l.from << '\t' << l.exit << '\t' << l.to << '\n';
    for (const PlayLink& p : g.plays) o << "play\t" << p.from << '\t' << p.to << '\t' << (p.skip_on_fast_forward ? 1 : 0) << '\n';
    for (const DataLink& l : g.data) {
        o << "data\t" << l.from << '\t' << escape(l.out_port) << '\t' << l.to << '\t' << escape(l.in_port) << '\n';
    }
    for (const VariableRead& r : g.reads) {
        o << "read\t" << escape(r.variable) << '\t' << r.node << '\t' << escape(r.port);
        if (!r.component.empty()) o << '\t' << escape(r.component);
        o << '\n';
    }
    for (const GraphComment& c : g.comments) {
        o << "comment\t" << c.id << '\t' << number(c.x) << '\t' << number(c.y) << '\t' << number(c.w) << '\t'
          << number(c.h) << '\t' << escape(c.text);
        if (c.lane || c.collapsed) o << '\t' << (c.lane ? "l" : "") << (c.collapsed ? "c" : "");
        o << '\n';
    }
    for (const GraphReroute& r : g.reroutes) {
        o << "reroute\t" << r.id << '\t' << number(r.x) << '\t' << number(r.y) << '\t';
        if (r.in_port.empty()) o << "exec\t" << r.from << '\t' << r.exit << '\t' << r.to << '\n';
        else o << "data\t" << r.from << '\t' << r.to << '\t' << escape(r.in_port) << '\n';
    }
    for (const GraphFunction& f : g.functions) {
        o << "func\t" << escape(f.name) << '\t' << f.entry;
        if (f.hash != 0 || f.semaphore != 0 || f.concurrency != 0 || !f.aliases.empty() || f.starts_at_end || f.full_concurrency != 0) {
            o << '\t' << hex(f.hash) << '\t' << f.semaphore << '\t' << f.concurrency << '\t';
            for (std::size_t i = 0; i < f.aliases.size(); ++i) o << (i ? "," : "") << hex(f.aliases[i]);
            if (f.aliases.empty()) o << '-';
            if (f.starts_at_end) o << "\tend";
            if (f.full_concurrency != 0) o << '\t' << f.full_concurrency;
        }
        o << '\n';
        for (const FunctionParamDecl& p : f.params) {
            o << "param\t" << escape(p.name) << '\t' << var_kind_name(p.kind);
            if (p.hash != 0 || p.actor_name) o << '\t' << hex(p.hash);
            if (p.actor_name) o << "\tactorname";
            o << '\n';
        }
    }
    for (const GraphAccessorOrder& a : g.accessor_orders) {
        o << "order\t" << a.node;
        for (const std::string& p : a.ports) o << '\t' << escape(p);
        o << '\n';
    }
    for (const GraphOperatorOrder& a : g.operator_orders) {
        o << "oporder\t" << a.node << '\t' << escape(a.port) << '\t' << escape(a.body) << '\n';
    }
    for (const GraphEntryFold& f : g.entry_folds) o << "listenat\t" << f.on_event << '\t' << f.target << '\n';
    // Written only when carried, so a graph without one keeps its version 2 text; a reader older than
    // this record refuses a graph that has it.
    if (g.thread_count != 0) {
        // An edited import has a line before it: 1, or 2 once rewired, and the last stock id. 0.2.1 reads both lines
        // and keeps the second.
        if (g.stock_last_id != 0 && (g.rewired || g.stock_last_id != highest_id(g))) {
            o << "threads\t" << (g.rewired ? 2 : 1) << '\t' << g.stock_last_id << '\n';
        }
        o << "threads\t" << g.thread_count << '\t' << g.thread_data_count << '\n';
    }
    if (!g.instance.empty()) o << "instance\t" << escape(g.instance) << '\n';
    for (const SaveCounter& c : g.save_counters) {
        o << "savecounter\t" << hex(c.node) << '\t' << hex(c.group) << '\t' << hex(c.key) << (c.variable ? "\tvariable" : "") << '\n';
    }
    for (const TraceCall& c : g.node_traces) {
        if (c.accessor.empty()) o << "trace\t" << hex(c.node) << '\t' << (c.after_inputs ? 1 : 0);
        else o << "accessortrace\t" << hex(c.node) << '\t' << escape(c.accessor);
        o << '\t' << c.level << '\t' << escape(c.format);
        for (const TraceArg& a : c.args) {
            switch (a.kind) {
            case TraceArg::Kind::Text: o << "\tt" << escape(a.text); break;
            case TraceArg::Kind::Int: o << "\ti" << hex(a.value); break;
            case TraceArg::Kind::Member: o << "\tm" << escape(a.text); break;
            case TraceArg::Kind::Computed: o << "\tc" << escape(a.text); break;
            case TraceArg::Kind::Data:
                o << '\t' << (a.width == 8 ? std::string("d") : "n" + std::to_string(a.width) + ":") << hex(a.value) << ':' << escape(a.text);
                break;
            }
        }
        o << '\n';
    }
    o << raw_graph_records(g);
    // Written only when the graph has sets, so every graph without one keeps its text byte for byte.
    if (detail::target_set_mutant() == detail::TargetSetMutant::TsetWriteAlways) o << "tsets\t0\n";
    if (!detail::tset_disabled()) {
        for (const TargetSet& s : g.target_sets) {
            o << "tset\t" << escape(s.name) << '\t' << static_cast<int>(s.kind) << '\t' << static_cast<int>(s.path) << '\t'
              << (s.restore_scale ? hex(f32_bits(*s.restore_scale)) : "-") << '\t'
              << (s.shard ? std::to_string(s.shard->first) + "/" + std::to_string(s.shard->second) : "-") << '\n';
            for (const u32 u : s.units) o << "tunit\t" << escape(s.name) << '\t' << u << '\n';
            for (const TargetBinding& b : s.bindings) {
                o << "tbind\t" << escape(s.name) << '\t' << b.node << '\t' << escape(b.port) << '\t' << static_cast<int>(b.field) << '\n';
            }
            for (const ObjectRow& r : s.rows) {
                o << "trow\t" << escape(s.name) << '\t' << static_cast<int>(r.actor.type) << '\t' << hex(r.actor.bits) << '\t'
                  << (r.actor.game_none ? "none" : r.actor.external ? "external" : "-") << '\t' << hex(r.material) << '\t'
                  << hex(r.parameter) << '\t' << static_cast<int>(r.path);
                for (const f32 v : r.restore) o << '\t' << hex(f32_bits(v));
                o << '\n';
            }
        }
    }
    return o.str();
}

Result<AuthoredGraph> parse_graph(std::string_view text) {
    AuthoredGraph g;
    std::size_t line_no = 0;
    const auto bad = [&](std::string_view why) {
        return std::vector{blocking("SCR.GRAPH.PARSE", "Line " + std::to_string(line_no) + " of the script graph " +
                                                           std::string(why) + ".")};
    };
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t end = text.find('\n', start);
        std::string_view line = text.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        start = end == std::string_view::npos ? text.size() + 1 : end + 1;
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) continue;
        if (line_no == 1) {
            if (line != kMagic && line != kMagicV1) return bad("is not an EchoConstruct graph header");
            continue;
        }
        const auto f = split_tabs(line);
        const std::string_view tag = f[0];
        if (tag == "var" && (f.size() == 3 || f.size() == 5 || f.size() == 6)) {
            const auto kind = var_kind_from_name(f[2]);
            if (!kind) return bad("names an unknown variable kind");
            GraphVariable v{unescape(f[1]), *kind};
            if (!is_identifier(v.name)) return bad("names a variable with something other than letters, digits and _");
            if (f.size() >= 5) {
                u64 initial{};
                if (!read_num(f[3], v.hash, 16)) return bad("has a malformed variable hash");
                if (f[4] != "-") {
                    if (!read_num(f[4], initial, 16)) return bad("has a malformed variable default");
                    v.initial = initial;
                }
            }
            if (f.size() == 6) {
                u64 id_key{};
                if (!read_num(f[5], id_key, 16)) return bad("has a malformed variable id key");
                v.id_key = id_key;
            }
            g.variables.push_back(std::move(v));
        } else if (tag == "vtext" && f.size() == 3) {
            const std::string name = unescape(f[1]);
            const auto v = std::find_if(g.variables.begin(), g.variables.end(), [&](const GraphVariable& x) { return x.name == name; });
            if (v == g.variables.end()) return bad("gives a starting text to a variable declared nowhere above it");
            std::string opening = unescape(f[2]);
            if (v->kind != VarKind::String || opening.empty() || opening.size() > kMaxVariableText || opening.find('\0') != std::string::npos) {
                return bad("has a starting text a text variable cannot hold");
            }
            v->initial_text = std::move(opening);
        } else if (tag == "vvector" && f.size() == 3) {
            const std::string name = unescape(f[1]);
            const auto v = std::find_if(g.variables.begin(), g.variables.end(), [&](const GraphVariable& x) { return x.name == name; });
            if (v == g.variables.end()) return bad("gives starting lanes to a variable declared nowhere above it");
            std::vector<u8> lanes;
            if (!bytes_from_hex(f[2], lanes) || lanes.empty() || lanes.size() != initial_bytes_size(v->kind) || v->initial) {
                return bad("has starting lanes its variable cannot hold");
            }
            v->initial_vector = std::move(lanes);
        } else if (tag == "node" && f.size() == 5) {
            GraphNode n;
            n.type = unescape(f[2]);
            if (!read_num(f[1], n.id) || !read_num(f[3], n.x) || !read_num(f[4], n.y)) return bad("has a malformed node");
            g.nodes.push_back(std::move(n));
        } else if (tag == "lit" && (f.size() == 6 || (f.size() == 7 && (f[6] == "none" || f[6] == "external")))) {
            u32 id{};
            int type{};
            Literal lit;
            if (!read_num(f[1], id) || !read_num(f[3], type) || !read_num(f[4], lit.bits, 16) || type < 0 ||
                (type > 7 && type != static_cast<int>(PinType::Real2))) {
                return bad("has a malformed literal");
            }
            lit.type = static_cast<PinType>(type);
            lit.empty_text = f[5] == "\\e";
            lit.text = lit.empty_text ? std::string{} : unescape(f[5]);
            lit.game_none = f.size() == 7 && f[6] == "none";
            lit.external = f.size() == 7 && f[6] == "external";
            if (lit.game_none && (lit.type != PinType::Actor || lit.bits != kMissingActor)) return bad("marks a literal that is not ~0 as the game's no object");
            if (lit.external && (lit.type != PinType::Actor || lit.bits == 0)) return bad("marks a literal that is not an object id as another level's object");
            GraphNode* n = g.node(id);
            if (n == nullptr) return bad("sets a literal on a node declared nowhere above it");
            n->literals[unescape(f[2])] = std::move(lit);
        } else if (tag == "nvar" && f.size() == 3) {
            u32 id{};
            if (!read_num(f[1], id)) return bad("has a malformed node variable");
            GraphNode* n = g.node(id);
            if (n == nullptr) return bad("names a variable for a node declared nowhere above it");
            n->variable = unescape(f[2]);
        } else if (tag == "data" && f.size() == 5) {
            DataLink l{0, unescape(f[2]), 0, unescape(f[4])};
            if (!read_num(f[1], l.from) || !read_num(f[3], l.to)) return bad("has a malformed data wire");
            g.data.push_back(std::move(l));
        } else if (tag == "link" && f.size() == 4) {
            ExecLink l;
            if (!read_num(f[1], l.from) || !read_num(f[2], l.exit) || !read_num(f[3], l.to)) return bad("has a malformed link");
            g.links.push_back(l);
        } else if (tag == "read" && (f.size() == 4 || f.size() == 5)) {
            VariableRead r{unescape(f[1]), 0, unescape(f[3]), f.size() == 5 ? unescape(f[4]) : std::string{}};
            if (!read_num(f[2], r.node)) return bad("has a malformed variable read");
            g.reads.push_back(std::move(r));
        } else if (tag == "comment" && (f.size() == 7 || f.size() == 8)) {
            GraphComment c;
            if (!read_num(f[1], c.id) || !read_num(f[2], c.x) || !read_num(f[3], c.y) || !read_num(f[4], c.w) ||
                !read_num(f[5], c.h)) {
                return bad("has a malformed comment");
            }
            c.text = unescape(f[6]);
            if (f.size() == 8) {
                c.lane = f[7] == "l" || f[7] == "lc";
                c.collapsed = f[7] == "c" || f[7] == "lc";
                if (!c.lane && !c.collapsed) return bad("has a malformed comment");
            }
            g.comments.push_back(std::move(c));
        } else if (tag == "reroute" && f.size() == 8 && (f[4] == "exec" || f[4] == "data")) {
            GraphReroute r;
            const bool exec = f[4] == "exec";
            if (!read_num(f[1], r.id) || !read_num(f[2], r.x) || !read_num(f[3], r.y) || !read_num(f[5], r.from) ||
                !read_num(f[exec ? 7 : 6], r.to) || (exec && !read_num(f[6], r.exit)) || (!exec && f[7].empty())) {
                return bad("has a malformed reroute");
            }
            if (!exec) r.in_port = unescape(f[7]);
            g.reroutes.push_back(std::move(r));
        } else if (tag == "delay" && (f.size() == 2 || (f.size() == 3 && f[2] == "0"))) {
            u32 id{};
            if (!read_num(f[1], id)) return bad("has a malformed delayed-init mark");
            GraphNode* n = g.node(id);
            if (n == nullptr) return bad("delays the init of a node declared nowhere above it");
            n->delayinit = f.size() == 2;
        } else if (tag == "liftedid" && f.size() == 3) {
            u32 id{};
            u64 lifted{};
            if (!read_num(f[1], id) || !read_num(f[2], lifted, 16)) return bad("has a malformed lifted node id");
            GraphNode* n = g.node(id);
            if (n == nullptr) return bad("gives a lifted id to a node declared nowhere above it");
            if (n->raw || n->lifted_id) return bad("gives a node a second lifted id");
            n->lifted_id = NodeId{lifted};
        } else if (tag == "delayearly" && f.size() == 2) {
            u32 id{};
            if (!read_num(f[1], id)) return bad("has a malformed early delayed-init mark");
            GraphNode* n = g.node(id);
            if (n == nullptr) return bad("marks the early delay of a node declared nowhere above it");
            n->delayinit_early = true;
        } else if (tag == "listener" && f.size() == 5) {
            u32 id{};
            VariableListenerStart l;
            if (!read_num(f[1], id) || !read_num(f[2], l.node, 16) || !read_num(f[3], l.key, 16) || !read_num(f[4], l.start)) {
                return bad("has a malformed change-listener start");
            }
            GraphNode* n = g.node(id);
            if (n == nullptr) return bad("starts a change listener from a node declared nowhere above it");
            n->listener = l;
        } else if (tag == "clip" && f.size() == 6) {
            u32 id{};
            u64 from{}, until{}, length{};
            u32 fps{};
            if (!read_num(f[1], id) || !read_num(f[2], from, 16) || !read_num(f[3], until, 16) || !read_num(f[4], length, 16) ||
                !read_num(f[5], fps, 16)) {
                return bad("has a malformed timeline clip");
            }
            GraphNode* n = g.node(id);
            if (n == nullptr || n->clip) return bad("makes a clip of a node declared nowhere above it, or twice");
            n->clip = NodeClip{static_cast<i64>(from), static_cast<i64>(until), static_cast<i64>(length), std::bit_cast<f32>(fps), {}};
        } else if (tag == "curve" && f.size() >= 6) {
            u32 id{}, lo{}, hi{};
            if (!read_num(f[1], id) || !read_num(f[3], lo, 16) || !read_num(f[4], hi, 16)) return bad("has a malformed curve");
            GraphNode* n = g.node(id);
            if (n == nullptr || !n->clip) return bad("gives a curve to a node that is not a clip above it");
            ClipCurve cv{unescape(f[2]), std::bit_cast<f32>(lo), std::bit_cast<f32>(hi), {}};
            for (std::size_t k = 5; k < f.size(); ++k) {
                std::array<u32, 6> v{};
                std::string_view rest = f[k];
                for (std::size_t i = 0; i < v.size(); ++i) {
                    const std::size_t comma = std::min(rest.find(','), rest.size());
                    if (!read_num(rest.substr(0, comma), v[i], 16) || (i + 1 < v.size()) == (comma == rest.size())) {
                        return bad("has a malformed curve key");
                    }
                    rest.remove_prefix(std::min(comma + 1, rest.size()));
                }
                cv.keys.push_back({std::bit_cast<f32>(v[0]), std::bit_cast<f32>(v[1]), std::bit_cast<f32>(v[2]), std::bit_cast<f32>(v[3]),
                                   std::bit_cast<f32>(v[4]), std::bit_cast<f32>(v[5])});
            }
            n->clip->curves.push_back(std::move(cv));
        } else if (tag == "play" && f.size() == 4) {
            PlayLink p;
            int skip{};
            if (!read_num(f[1], p.from) || !read_num(f[2], p.to) || !read_num(f[3], skip) || (skip != 0 && skip != 1)) {
                return bad("has a malformed play link");
            }
            p.skip_on_fast_forward = skip == 1;
            g.plays.push_back(p);
        } else if (tag == "exit" && f.size() == 4) {
            u32 id{};
            CatalogExit x;
            if (!read_num(f[1], id) || !read_num(f[2], x.ordinal) || !read_num(f[3], x.name_hash, 16)) return bad("has a malformed exit pin");
            GraphNode* n = g.node(id);
            if (n == nullptr) return bad("gives an exit pin to a node declared nowhere above it");
            if (exit_of(n->exits, x.ordinal) != nullptr) return bad("gives a node two exit pins with one ordinal");
            n->exits.push_back(x);
        } else if (tag == "open" && f.size() == 3) {
            u32 id{}, ordinal{};
            if (!read_num(f[1], id) || !read_num(f[2], ordinal)) return bad("has a malformed open exit");
            GraphNode* n = g.node(id);
            if (n == nullptr) return bad("opens an exit of a node declared nowhere above it");
            if (std::find(n->open_exits.begin(), n->open_exits.end(), ordinal) != n->open_exits.end()) return bad("opens one exit twice");
            n->open_exits.push_back(ordinal);
        } else if (tag == "func" && (f.size() == 3 || (f.size() >= 7 && f.size() <= 9))) {
            GraphFunction fn{unescape(f[1])};
            if (!read_num(f[2], fn.entry)) return bad("has a malformed function");
            if (f.size() >= 7) {
                fn.starts_at_end = f.size() > 7 && f[7] == "end";
                const std::size_t full = fn.starts_at_end ? 8 : 7;
                if (!read_num(f[3], fn.hash, 16) || !read_num(f[4], fn.semaphore) || !read_num(f[5], fn.concurrency) || f.size() > full + 1 ||
                    (f.size() > full && !read_num(f[full], fn.full_concurrency))) {
                    return bad("has a malformed function");
                }
                for (std::string_view rest = f[6]; rest != "-" && !rest.empty();) {
                    const std::size_t comma = std::min(rest.find(','), rest.size());
                    u64 alias{};
                    if (!read_num(rest.substr(0, comma), alias, 16)) return bad("has a malformed function alias");
                    fn.aliases.push_back(alias);
                    rest.remove_prefix(std::min(comma + 1, rest.size()));
                }
            }
            g.functions.push_back(std::move(fn));
        } else if (tag == "param" && f.size() >= 3 && f.size() <= 5 && !g.functions.empty()) {
            const auto kind = var_kind_from_name(f[2]);
            if (!kind) return bad("names an unknown parameter kind");
            FunctionParamDecl p{unescape(f[1]), *kind};
            if (f.size() >= 4 && !read_num(f[3], p.hash, 16)) return bad("has a malformed parameter hash");
            if (f.size() == 5) {
                if (f[4] != "actorname" || *kind != VarKind::Symbol) return bad("has a malformed parameter type");
                p.actor_name = true;
            }
            g.functions.back().params.push_back(std::move(p));
        } else if (tag == "order" && f.size() >= 3) {
            GraphAccessorOrder a;
            if (!read_num(f[1], a.node)) return bad("has a malformed accessor order");
            if (g.node(a.node) == nullptr) return bad("orders the accessors of a node declared nowhere above it");
            for (std::size_t k = 2; k < f.size(); ++k) a.ports.push_back(unescape(f[k]));
            g.accessor_orders.push_back(std::move(a));
        } else if (tag == "oporder" && f.size() == 4) {
            GraphOperatorOrder a;
            if (!read_num(f[1], a.node)) return bad("has a malformed operator order");
            if (g.node(a.node) == nullptr) return bad("orders an operator chain into a node declared nowhere above it");
            a.port = unescape(f[2]);
            a.body = unescape(f[3]);
            g.operator_orders.push_back(std::move(a));
        } else if (tag == "listenat" && f.size() == 3) {
            GraphEntryFold e;
            if (!read_num(f[1], e.on_event) || !read_num(f[2], e.target)) return bad("has a malformed listener fold");
            if (g.node(e.on_event) == nullptr || g.node(e.target) == nullptr) {
                return bad("folds a listener between nodes declared nowhere above it");
            }
            g.entry_folds.push_back(e);
        } else if (tag == "instance" && f.size() == 2 && !f[1].empty()) {
            g.instance = unescape(f[1]);
        } else if ((tag == "tset" || tag == "tunit" || tag == "tbind" || tag == "trow") && detail::tset_disabled()) {
            continue;
        } else if (tag == "tset" && f.size() == 6) {
            TargetSet s{unescape(f[1])};
            u32 kind = 0, path = 0;
            if (!read_num(f[2], kind) || kind > 1 || !read_num(f[3], path) || path > 3) return bad("has a malformed target set");
            s.kind = static_cast<TargetKind>(kind);
            s.path = static_cast<ModelPath>(path);
            if (f[4] != "-") {
                u32 bits = 0;
                if (!read_num(f[4], bits, 16)) return bad("has a malformed target set scale");
                s.restore_scale = std::bit_cast<f32>(bits);
            }
            if (f[5] != "-") {
                const std::size_t slash = f[5].find('/');
                u16 k = 0, n = 0;
                if (slash == std::string_view::npos || !read_num(f[5].substr(0, slash), k) || !read_num(f[5].substr(slash + 1), n) || k >= n) {
                    return bad("has a malformed target set shard");
                }
                s.shard = std::pair{k, n};
            }
            if (std::ranges::any_of(g.target_sets, [&](const TargetSet& t) { return t.name == s.name; })) return bad("declares a target set twice");
            g.target_sets.push_back(std::move(s));
        } else if ((tag == "tunit" && f.size() == 3) || (tag == "tbind" && f.size() == 5) || (tag == "trow" && f.size() == 12)) {
            const std::string name = unescape(f[1]);
            const auto set = std::ranges::find(g.target_sets, name, &TargetSet::name);
            if (set == g.target_sets.end()) return bad("fills a target set declared nowhere above it");
            if (tag == "tunit") {
                u32 unit = 0;
                if (!read_num(f[2], unit)) return bad("has a malformed target set unit");
                set->units.push_back(unit);
            } else if (tag == "tbind") {
                TargetBinding b;
                u32 field = 0;
                if (!read_num(f[2], b.node) || !read_num(f[4], field) || field > static_cast<u32>(TargetField::RestoreW)) {
                    return bad("has a malformed target set binding");
                }
                b.port = unescape(f[3]);
                b.field = static_cast<TargetField>(field);
                set->bindings.push_back(std::move(b));
            } else {
                ObjectRow r;
                u32 type = 0, path = 0;
                if (!read_num(f[2], type) || !read_num(f[3], r.actor.bits, 16) || !read_num(f[5], r.material, 16) ||
                    !read_num(f[6], r.parameter, 16) || !read_num(f[7], path) || path > 3) {
                    return bad("has a malformed target set row");
                }
                r.actor.type = static_cast<PinType>(type);
                r.actor.game_none = f[4] == "none";
                r.actor.external = f[4] == "external";
                r.path = static_cast<ModelPath>(path);
                for (std::size_t i = 0; i < 4; ++i) {
                    u32 bits = 0;
                    if (!read_num(f[8 + i], bits, 16)) return bad("has a malformed target set restore value");
                    r.restore[i] = std::bit_cast<f32>(bits);
                }
                set->rows.push_back(std::move(r));
            }
        } else if (tag == "threads" && f.size() == 3) {
            g.rewired = g.thread_count == 2;   // a line before this one, if any
            g.stock_last_id = g.thread_data_count;
            if (!read_num(f[1], g.thread_count) || !read_num(f[2], g.thread_data_count) || g.thread_count == 0) {
                return bad("has a malformed thread pool size");
            }
        } else if (tag == "savecounter" && (f.size() == 4 || (f.size() == 5 && f[4] == "variable"))) {
            SaveCounter c;
            c.variable = f.size() == 5;
            if (!read_num(f[1], c.node, 16) || !read_num(f[2], c.group, 16) || !read_num(f[3], c.key, 16)) {
                return bad("has a malformed save counter");
            }
            g.save_counters.push_back(c);
        } else if ((tag == "trace" || tag == "accessortrace") && f.size() >= 5) {
            TraceCall c;
            u32 after = 0, level = 0;
            const bool opens_accessor = tag == "accessortrace";
            if (opens_accessor) c.accessor = unescape(f[2]);
            if (!read_num(f[1], c.node, 16) || (opens_accessor ? c.accessor.empty() : !read_num(f[2], after) || after > 1) ||
                !read_num(f[3], level)) {
                return bad("has a malformed trace call");
            }
            c.after_inputs = after == 1;
            c.level = static_cast<i32>(level);
            c.format = unescape(f[4]);
            for (std::size_t k = 5; k < f.size(); ++k) {
                if (f[k].empty()) return bad("has a malformed trace argument");
                const std::string_view body = f[k].substr(1);
                TraceArg& a = c.args.emplace_back();
                switch (f[k][0]) {
                case 't': a.kind = TraceArg::Kind::Text; a.text = unescape(body); break;
                case 'm': a.kind = TraceArg::Kind::Member; a.text = unescape(body); break;
                case 'c': a.kind = TraceArg::Kind::Computed; a.text = unescape(body); break;
                case 'i': a.kind = TraceArg::Kind::Int; if (!read_num(body, a.value, 16)) return bad("has a malformed trace argument"); break;
                case 'd': {
                    const std::size_t colon = body.find(':');
                    a.kind = TraceArg::Kind::Data;
                    if (colon == std::string_view::npos || colon + 1 == body.size() || !read_num(body.substr(0, colon), a.value, 16)) {
                        return bad("has a malformed trace argument");
                    }
                    a.text = unescape(body.substr(colon + 1));
                    break;
                }
                case 'n': {
                    const std::size_t width_end = body.find(':');
                    const std::size_t colon = width_end == std::string_view::npos ? width_end : body.find(':', width_end + 1);
                    u32 width = 0;
                    a.kind = TraceArg::Kind::Data;
                    if (colon == std::string_view::npos || colon + 1 == body.size() || !read_num(body.substr(0, width_end), width) ||
                        (width != 1 && width != 2 && width != 4) ||
                        !read_num(body.substr(width_end + 1, colon - width_end - 1), a.value, 16)) {
                        return bad("has a malformed trace argument");
                    }
                    a.width = width;
                    a.text = unescape(body.substr(colon + 1));
                    break;
                }
                default: return bad("has a malformed trace argument");
                }
            }
            g.node_traces.push_back(std::move(c));
        } else if (const RawParse raw = parse_raw_record(g, f); raw != RawParse::NotRaw) {
            if (raw == RawParse::Bad) return bad("has a malformed stock block record");
        } else {
            return bad("is not a record this editor writes");
        }
    }
    if (line_no == 0) return bad("is empty");
    if (g.thread_count != 0 && g.stock_last_id == 0) g.stock_last_id = highest_id(g);
    return g;
}

// Inputs a placed node starts with when stock's zero would hide what the user wants. DebugPrint logs at level
// 1 << loglevel and nevr drops debug (0) lines, so a placed print starts at info. Lifted nodes keep their own.
constexpr std::pair<std::string_view, u64> kPlacedPortDefaults[] = {{"loglevel", 1}};
constexpr u64 kPlacedListenerLimit = 5;   // the game's own listeners that want more than 1 mostly take 5

Edit add_node(const AuthoredGraph& g, const NodeCatalog& c, std::string_view type, float x, float y) {
    const NodeTypeInfo* e = c.find(type);
    if (e == nullptr) return refuse("There is no script node type named '" + std::string(type) + "'.");
    if (detail::g_mutant_restrict_uncompilable && !e->unsupported.empty()) return refuse(e->unsupported);
    AuthoredGraph out = g;
    GraphNode& added = out.nodes.emplace_back(GraphNode{out.next_id(), std::string(type), x, y, {}});
    // The engine asks an expression for every input (SCR.GRAPH.EXPR_INPUT_UNSET), so number and true/false inputs
    // start at 0 / false; a wire or variable dropped on one replaces it (clear_input).
    for (const CatalogPort& p : e->ports) {
        if (!e->is_expression || detail::g_mutant_unseeded_inputs) break;
        if (p.output || (p.type != PinType::Int && p.type != PinType::Real && p.type != PinType::Bool)) continue;
        if (detail::g_mutant_default_skips_vector && vector_input_of(*e, p.name) != nullptr) continue;
        added.literals[p.name] = Literal{p.type, 0, {}};
    }
    // Stock value steps name an actor or component here only to read another object's value; ~0 is "none".
    for (const std::string_view port : {"actorname", "componentname"}) {
        const CatalogPort* p = port_of(*e, port);
        if (e->is_expression && p != nullptr && !p->output && p->type == PinType::Symbol) added.literals[std::string(port)] = Literal{PinType::Symbol, ~u64{0}, {}};
    }
    for (const auto& [port, value] : kPlacedPortDefaults) {
        const CatalogPort* p = port_of(*e, port);
        if (p != nullptr && !p->output && p->type == PinType::Int) added.literals[std::string(port)] = Literal{PinType::Int, value, {}};
    }
    // Every stock script measures between the objects' own places: their transforms, with no model or joint named.
    if (e->name == "DistanceExpression") {
        for (const std::string_view port : {"component", "targetcomponent"}) added.literals[std::string(port)] = Literal{PinType::Symbol, static_cast<u64>(rad_hash("ncaTransform")), {}};
        for (const std::string_view port : {"sourcemodel", "sourcejointorrefpoint", "targetmodel", "targetjointorrefpoint"})
            added.literals[std::string(port)] = Literal{PinType::Symbol, ~u64{0}, {}};
    }
    // Without a limit the game drops an event that comes while the steps for the one before still run: a second player's press.
    if (e->role == NodeRole::OnEvent) added.literals["limit"] = Literal{PinType::Int, kPlacedListenerLimit, {}};
    return accept(std::move(out));
}

bool has_receiver(const AuthoredGraph& g, const GraphNode& send) {
    const auto typed = send.literals.find("peer");
    return (typed != send.literals.end() && typed->second.bits != 0 && typed->second.bits != ~u64{0}) ||
           std::ranges::any_of(g.data, [&](const DataLink& d) { return d.to == send.id && d.in_port == "peer"; }) ||
           std::ranges::any_of(g.reads, [&](const VariableRead& r) { return r.node == send.id && r.port == "peer"; });
}

Edit with_receiver(Edit placed, const NodeCatalog& c, u32 node) {
    const GraphNode* send = placed.graph ? placed.graph->node(node) : nullptr;
    if (send == nullptr || send->type != kNetworkSendType || has_receiver(*placed.graph, *send)) return placed;
    const Edit peers = add_node(*placed.graph, c, "R15NetPeerExpression", send->x - 240.0f, send->y + 150.0f);
    if (!peers.graph) return peers;
    return connect_data(*peers.graph, c, peers.graph->nodes.back().id, "selfandallpeers", node, "peer");
}

static void set_clip_window(NodeInstance& inst, const NodeClip& clip) {
    inst.port_values.push_back({std::string(kClipStartPort), ConstValue{false, static_cast<u64>(clip.start_us)}});
    inst.port_values.push_back({std::string(kClipEndPort), ConstValue{false, static_cast<u64>(clip.end_us)}});
    inst.port_values.push_back({std::string(kClipLengthPort), ConstValue{false, static_cast<u64>(clip.length_us)}});
    inst.port_values.push_back({std::string(kClipFpsPort), ConstValue{false, f32_bits(clip.fps)}});
}

std::string clip_problem(const AuthoredGraph& g, const NodeCatalog& c, const GraphNode& n, const NodeClip& clip) {
    const NodeTypeInfo* e = c.find(n.type);
    const std::string label = node_label(g, c, n.id);
    if (!can_be_clip(e)) return label + " is not a game step, so it cannot be a timeline clip.";
    if (clip.start_us < 0 || clip.end_us < clip.start_us || clip.length_us < 0) {
        return label + "'s clip must start at 0 s or later and end no earlier than it starts.";
    }
    if (!clip.curves.empty() && e->role == NodeRole::SetVariable) return label + " sets one value; a curve cannot animate it.";
    if (!clip.curves.empty() && (!std::isfinite(clip.fps) || clip.fps <= 0.0f)) return label + "'s clip needs a frame rate above 0.";
    std::set<std::string_view> animated;
    for (const ClipCurve& cv : clip.curves) {
        const CatalogPort* p = port_of(*e, cv.port);
        if (p == nullptr || p->output || p->type != PinType::Real) return label + " has no number input '" + cv.port + "' to animate.";
        if (!animated.insert(cv.port).second) return label + " animates '" + cv.port + "' with two curves.";
        if (n.literals.count(cv.port) != 0 ||
            std::any_of(g.data.begin(), g.data.end(), [&](const DataLink& l) { return l.to == n.id && l.in_port == cv.port; }) ||
            std::any_of(g.reads.begin(), g.reads.end(), [&](const VariableRead& r) { return r.node == n.id && r.port == cv.port; })) {
            return label + " -> '" + cv.port + "' is animated by a curve and also set another way; keep one.";
        }
        if (cv.keys.empty()) return label + " -> '" + cv.port + "' has a curve with no keys.";
        bool finite = std::isfinite(cv.lo) && std::isfinite(cv.hi) && cv.lo <= cv.hi;
        for (std::size_t k = 0; k < cv.keys.size(); ++k) {
            const CurveKey& key = cv.keys[k];
            for (const float v : {key.frame, key.value, key.in_frame, key.in_value, key.out_frame, key.out_value}) finite = finite && std::isfinite(v);
            // two keys on one frame are a step, which stock curves use (0857cf65a1af60b8)
            if (k > 0 && !(cv.keys[k - 1].frame <= key.frame)) return label + " -> '" + cv.port + "' has keys out of frame order.";
        }
        if (!finite) return label + " -> '" + cv.port + "' has a curve value or frame range that is not a finite number.";
    }
    if (std::any_of(g.links.begin(), g.links.end(), [&](const ExecLink& l) { return l.from == n.id; })) {
        return label + " is a timeline clip, which ends its thread; remove its exit links first.";
    }
    return {};
}

Edit set_node_clip(const AuthoredGraph& g, const NodeCatalog& c, u32 node, std::optional<NodeClip> clip) {
    const GraphNode* n = g.node(node);
    if (n == nullptr) return refuse("That node no longer exists.");
    if (clip) {
        if (std::string why = clip_problem(g, c, *n, *clip); !why.empty()) return refuse(std::move(why));
    }
    AuthoredGraph out = g;
    out.node(node)->clip = std::move(clip);
    if (out == g) return refuse_unchanged("The clip is unchanged.");
    return accept(std::move(out));
}

Edit connect_play(const AuthoredGraph& g, const NodeCatalog& c, u32 from, u32 to, bool skip_on_fast_forward) {
    const GraphNode* a = g.node(from);
    const GraphNode* b = g.node(to);
    if (a == nullptr || b == nullptr) return refuse("That node no longer exists.");
    if (a->type != kPlayTimelineType) return refuse("Only a Play Timeline plays clips.");
    const NodeTypeInfo* eb = c.find(b->type);
    if (b->raw == std::nullopt && (eb == nullptr || eb->is_flow || is_value_node(*eb))) {
        return refuse("A Play Timeline starts a thread at a step; '" + (eb ? eb->friendly : b->type) + "' is not one.");
    }
    AuthoredGraph out = g;
    const auto at = std::find_if(out.plays.begin(), out.plays.end(), [&](const PlayLink& p) { return p.from == from && p.to == to; });
    if (at != out.plays.end()) {
        at->skip_on_fast_forward = skip_on_fast_forward;
    } else {
        if (std::count_if(g.plays.begin(), g.plays.end(), [&](const PlayLink& p) { return p.from == from; }) >= 64) {
            return refuse("A Play Timeline starts at most 64 threads.");
        }
        out.plays.push_back({from, to, skip_on_fast_forward});
    }
    if (out == g) return refuse("That link is already there.");
    return accept(std::move(out));
}

Edit disconnect_play(const AuthoredGraph& g, u32 from, u32 to) {
    AuthoredGraph out = g;
    std::erase_if(out.plays, [&](const PlayLink& p) { return p.from == from && p.to == to; });
    if (out == g) return refuse("There is no such link.");
    return accept(std::move(out));
}

Edit remove_nodes(const AuthoredGraph& g, std::span<const u32> ids) {
    const auto gone = [&](u32 id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
    AuthoredGraph out = g;
    std::erase_if(out.nodes, [&](const GraphNode& n) { return gone(n.id); });
    std::erase_if(out.links, [&](const ExecLink& l) { return gone(l.from) || gone(l.to); });
    std::erase_if(out.plays, [&](const PlayLink& p) { return gone(p.from) || gone(p.to); });
    std::erase_if(out.raw_edges, [&](const RawEdge& e) {
        return (e.t.from.slot() == 0 && gone(e.t.from.node_hash())) || (e.t.to.slot() == 0 && gone(e.t.to.node_hash()));
    });
    std::erase_if(out.data, [&](const DataLink& l) { return gone(l.from) || gone(l.to); });
    std::erase_if(out.reads, [&](const VariableRead& r) { return gone(r.node); });
    std::erase_if(out.comments, [&](const GraphComment& cm) { return gone(cm.id); });
    std::erase_if(out.reroutes, [&](const GraphReroute& r) { return gone(r.id) || gone(r.from) || gone(r.to); });
    std::erase_if(out.accessor_orders, [&](const GraphAccessorOrder& a) { return gone(a.node); });
    std::erase_if(out.operator_orders, [&](const GraphOperatorOrder& a) { return gone(a.node); });
    std::erase_if(out.entry_folds, [&](const GraphEntryFold& f) { return gone(f.on_event) || gone(f.target); });
    if (detail::target_set_mutant() != detail::TargetSetMutant::RemoveKeepsUnit) {
        for (TargetSet& s : out.target_sets) {
            std::erase_if(s.units, gone);
            std::erase_if(s.bindings, [&](const TargetBinding& b) { return gone(b.node); });
        }
        std::erase_if(out.target_sets, [](const TargetSet& s) { return s.units.empty(); });
    }
    if (out == g) return refuse("Nothing to delete.");
    return accept(std::move(out));
}

std::string external_arg_port(std::size_t k, u64 name) {
    char hash[17];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(name));
    return "arg" + std::to_string(k) + ":" + hash;
}

std::string external_out_port(std::size_t k, u64 name) { return "out" + external_arg_port(k, name).substr(3); }

std::optional<std::pair<std::size_t, u64>> parse_external_out_port(std::string_view port) {
    if (!port.starts_with("out")) return std::nullopt;
    return parse_external_arg_port("arg" + std::string(port.substr(3)));
}

// Graphs saved before the hash was zero-padded name a hash with a leading zero nibble in 15 digits.
std::optional<std::pair<std::size_t, u64>> parse_external_arg_port(std::string_view port) {
    const std::size_t colon = port.find(':');
    if (!port.starts_with("arg") || colon == std::string_view::npos || colon == 3 || port.size() - colon - 1 == 0 ||
        port.size() - colon - 1 > 16)
        return std::nullopt;
    std::size_t k = 0;
    for (const char ch : port.substr(3, colon - 3)) {
        if (ch < '0' || ch > '9') return std::nullopt;
        k = k * 10 + static_cast<std::size_t>(ch - '0');
    }
    const auto name = parse_hex("0x" + std::string(port.substr(colon + 1)));
    if (!name) return std::nullopt;
    return std::pair{k, *name};
}

// The argument port a component port `arg<k>:<hash>.x` or a mark `arg<k>:<hash>.vector` belongs to; empty for any other port.
static std::string external_vector_arg(std::string_view port) {
    const std::size_t dot = port.rfind('.');
    if (dot == std::string_view::npos || !parse_external_arg_port(port.substr(0, dot))) return {};
    const std::string_view field = port.substr(dot + 1);
    const bool component = field.size() == 1 && std::string_view("xyzw").find(field) != std::string_view::npos;
    return component || field == "vector" ? std::string(port.substr(0, dot)) : std::string();
}

namespace {

// A parameter's alignment in codegen's funcdata struct: its prelude type's widest member.
u64 param_alignment(VarKind k) {
    switch (k) {
        case VarKind::Flag:
        case VarKind::String: return 1;
        case VarKind::Actor:
        case VarKind::Symbol:
        case VarKind::AssetElement: return 8;
        default: return 4;
    }
}

// The pin of a call's output: a value the call can copy out whole.
std::optional<PinType> call_output_type(VarKind k) {
    switch (k) {
        case VarKind::Flag:
        case VarKind::Int:
        case VarKind::Real:
        case VarKind::Symbol: return pin_type_of_kind(k);
        case VarKind::Real2:  return lift_kind_off("call_output_real2") ? std::nullopt : std::optional(PinType::Real2);
        case VarKind::Real3:  return lift_kind_off("call_output_real3") ? std::nullopt : std::optional(PinType::Vector);
        case VarKind::String: return lift_kind_off("call_output_text") ? std::nullopt : std::optional(PinType::FixedText);
        default:              return std::nullopt;
    }
}

// The type a Set Function Output node takes from a call's output.
std::optional<PinType> function_output_type(std::string_view node_type) {
    if (const ScalarFunctionOutput* scalar = scalar_function_output(node_type)) return scalar->type;
    if (node_type == kSetFunctionOutputType) return call_output_type(VarKind::String);
    const VectorFunctionOutput* vector = vector_function_output(node_type);
    return vector != nullptr ? call_output_type(vector->kind) : std::nullopt;
}

// The parameters a Set Function Output in `f`'s own body sets and a call can copy out, matched by its block offset.
std::set<std::string> function_outputs(const AuthoredGraph& g, const GraphFunction& f) {
    std::set<std::string> outputs;
    const bool any = std::any_of(g.nodes.begin(), g.nodes.end(), [](const GraphNode& n) { return function_output_type(n.type).has_value(); });
    if (!any) return outputs;
    std::map<u64, const FunctionParamDecl*> at_offset;
    u64 offset = 0;
    for (const FunctionParamDecl& p : f.params) {
        const u64 size = detail::var_size(p.kind);
        if (size == 0) break;   // a kind codegen does not size: the later offsets are unknown
        const u64 align = param_alignment(p.kind);
        offset = (offset + align - 1) / align * align;
        at_offset[offset] = &p;
        offset += size;
    }
    std::unordered_map<u32, std::vector<u32>> next;
    for (const ExecLink& l : g.links) next[l.from].push_back(l.to);
    std::set<u32> body;
    std::vector<u32> todo{f.entry};
    while (!todo.empty()) {
        const u32 id = todo.back();
        todo.pop_back();
        if (!body.insert(id).second) continue;
        if (const auto out = next.find(id); out != next.end()) todo.insert(todo.end(), out->second.begin(), out->second.end());
        const GraphNode* n = g.node(id);
        if (n == nullptr || n->raw) continue;
        const auto type = function_output_type(n->type);
        const auto fparam = n->literals.find("output.fparam");
        if (!type || fparam == n->literals.end()) continue;
        const auto param = at_offset.find(fparam->second.bits);
        if (param != at_offset.end() && call_output_type(param->second->kind) == type) outputs.insert(param->second->name);
    }
    return outputs;
}

}  // namespace

std::vector<CatalogPort> node_ports(const AuthoredGraph& g, const NodeCatalog& c, u32 node) {
    const GraphNode* n = g.node(node);
    const NodeTypeInfo* e = n ? c.find(n->type) : nullptr;
    if (e == nullptr) return {};
    std::vector<CatalogPort> ports = e->ports;
    if (e->is_expression) {
        std::set<std::string> parted;   // 2D inputs fed by their parts
        const auto add_parts = [&](std::string_view port) {
            const CatalogPort* whole = real2_input_of(*e, port);
            if (whole == nullptr || !parted.insert(whole->name).second) return;
            for (const char axis : std::string_view("xy")) ports.push_back({whole->name + '.' + axis, type_code_of(PinType::Real), PinType::Real});
        };
        for (const DataLink& l : g.data) if (l.to == node) add_parts(l.in_port);
        for (const VariableRead& r : g.reads) if (r.node == node) add_parts(r.port);
        for (const auto& [port, literal] : n->literals) add_parts(port);
    }
    if (e->role == NodeRole::GetVariable || e->role == NodeRole::SetVariable) {
        const GraphVariable* v = find_variable(g, n->variable);
        const auto t = v ? value_pin_type(e->role, v->kind) : std::nullopt;
        if (t) ports.push_back({"value", type_code_of(*t), *t, e->role == NodeRole::GetVariable});
        if (v != nullptr && e->role == NodeRole::SetVariable) {
            const PinType part_type = variable_part_type(v->kind);
            for (const std::string_view part : variable_parts(v->kind)) {
                ports.push_back({"value." + std::string(part), type_code_of(part_type), part_type, false});
            }
        }
    }
    if (e->role == NodeRole::CallExternal) {
        // the arguments the node carries, in call order, typed by their value or variable
        std::map<std::size_t, CatalogPort> args;
        for (const auto& [port, lit] : n->literals) {
            const std::string base = port.ends_with(".fparam") ? port.substr(0, port.size() - 7) : port;
            if (const auto arg = parse_external_arg_port(base)) args[arg->first] = {base, type_code_of(lit.type), lit.type};
        }
        for (const VariableRead& r : g.reads) {
            const auto arg = r.node == node ? parse_external_arg_port(r.port) : std::nullopt;
            const GraphVariable* v = arg ? find_variable(g, r.variable) : nullptr;
            const auto t = v ? pin_type_of_kind(v->kind) : std::nullopt;
            if (t) args[arg->first] = {r.port, type_code_of(*t), *t};
        }
        for (const DataLink& l : g.data) {
            const auto arg = l.to == node ? parse_external_arg_port(l.in_port) : std::nullopt;
            const GraphNode* from = arg ? g.node(l.from) : nullptr;
            const NodeTypeInfo* source = from ? c.find(from->type) : nullptr;
            if (source == nullptr || source->role == NodeRole::CallExternal) continue;
            for (const CatalogPort& p : node_ports(g, c, l.from)) {
                if (p.output && p.name == l.out_port) args[arg->first] = {l.in_port, p.type_code, p.type};
            }
        }
        for (auto& [k, p] : args) ports.push_back(std::move(p));
        for (const auto& [port, lit] : n->literals) {
            if (!port.ends_with(".vector")) continue;
            const std::string arg = external_vector_arg(port);
            for (const char axis : vector_components(static_cast<VarKind>(lit.bits)))
                if (!arg.empty()) ports.push_back({arg + "." + axis, type_code_of(PinType::Real), PinType::Real});
        }
        // the variables the call's outputs are copied into, in getparam order
        std::map<std::size_t, CatalogPort> outs;
        for (const VariableRead& r : g.reads) {
            const auto output = r.node == node ? parse_external_out_port(r.port) : std::nullopt;
            const GraphVariable* v = output ? find_variable(g, r.variable) : nullptr;
            const auto t = v ? pin_type_of_kind(v->kind) : std::nullopt;
            if (t) outs[output->first] = {r.port, type_code_of(*t), *t};
        }
        for (auto& [k, p] : outs) ports.push_back(std::move(p));
        // a target held in a symbol variable rather than the constant
        if (std::any_of(g.reads.begin(), g.reads.end(), [&](const VariableRead& r) { return r.node == node && r.port == "target"; })) {
            ports.push_back({"target", type_code_of(PinType::Symbol), PinType::Symbol});
        }
    }
    if (e->role == NodeRole::CustomStep) {
        const auto setting = [&](std::size_t line, std::string_view field) -> std::optional<u64> {
            const auto it = n->literals.find(step_line_port(line, field));
            return it == n->literals.end() ? std::nullopt : std::optional<u64>(it->second.bits);
        };
        const auto add_input = [&](std::size_t line, const std::string& field, VarKind kind) {
            const std::string port = step_line_port(line, field);
            if (const auto t = pin_type_of_kind(kind)) ports.push_back({port, type_code_of(*t), *t});
            else for (const char axis : vector_components(kind)) ports.push_back({port + "." + axis, type_code_of(PinType::Real), PinType::Real});
        };
        for (std::size_t line = 0; const auto op = setting(line, "op"); ++line) {
            if (static_cast<StepLineOp>(*op) == StepLineOp::SetVariable) {
                const auto target = std::find_if(g.reads.begin(), g.reads.end(), [&](const VariableRead& r) {
                    return r.node == node && r.port == step_line_port(line, "target");
                });
                const GraphVariable* v = target == g.reads.end() ? nullptr : find_variable(g, target->variable);
                if (v != nullptr) add_input(line, "target", v->kind);
            }
            if (const auto kind = setting(line, "type"); kind && setting(line, "source").value_or(0) == 0) add_input(line, "value", static_cast<VarKind>(*kind));
            add_input(line, "when", VarKind::Flag);
            if (static_cast<StepLineOp>(*op) == StepLineOp::CallExternal) add_input(line, "actor", VarKind::Actor);
            for (const auto& [port, literal] : n->literals) {
                const auto at = parse_step_line_port(port);
                if (at && at->line == line && at->field.starts_with("arg.") && at->field.ends_with(".type"))
                    add_input(line, std::string(at->field.substr(0, at->field.size() - 5)), static_cast<VarKind>(literal.bits));
            }
        }
    }
    if (e->role == NodeRole::PassThrough) {
        // the inputs an imported stock graph wires or reads into a bodiless step, typed by what feeds them
        std::map<std::string, CatalogPort> held;
        for (const VariableRead& r : g.reads) {
            const GraphVariable* v = r.node == node ? find_variable(g, r.variable) : nullptr;
            if (const auto t = v ? pin_type_of_kind(v->kind) : std::nullopt) held[r.port] = {r.port, type_code_of(*t), *t};
        }
        for (const DataLink& l : g.data) {
            if (l.to != node) continue;
            for (const CatalogPort& p : node_ports(g, c, l.from)) {
                if (p.output && p.name == l.out_port) held[l.in_port] = {l.in_port, p.type_code, p.type};
            }
        }
        for (auto& [name, p] : held) ports.push_back(std::move(p));
    }
    if (vector_function_output(n->type) != nullptr) {
        if (const auto whole = function_output_type(n->type)) ports.push_back({"value", type_code_of(*whole), *whole});   // from a call's output only
    }
    if (e->role == NodeRole::CallFunction) {
        if (const GraphFunction* f = find_function(g, n->variable)) {
            for (const FunctionParamDecl& p : f->params) {
                if (const auto t = pin_type_of_kind(p.kind)) {
                    ports.push_back({p.name, type_code_of(*t), *t});
                    continue;
                }
                const std::string_view axes = vector_components(p.kind);
                if (axes.empty()) continue;
                const PinType whole = p.kind == VarKind::Real2 ? PinType::Real2 : PinType::Vector;
                ports.push_back({p.name, type_code_of(whole), whole});
                const bool fed = std::any_of(g.reads.begin(), g.reads.end(), [&](const VariableRead& r) { return r.node == node && r.port == p.name; }) ||
                                 std::any_of(g.data.begin(), g.data.end(), [&](const DataLink& l) { return l.to == node && l.in_port == p.name; });
                if (fed || lift_kind_off("graph_vector_arg_components")) continue;
                for (const char axis : axes) ports.push_back({p.name + "." + axis, type_code_of(PinType::Real), PinType::Real});
            }
            // what a number, flag, symbol or 2D output holds once the call returns, for a Set Variable to store: only an
            // output the function sets, or one this call's output is already wired from (an imported copy)
            const std::set<std::string> set_by_callee = lift_kind_off("call_output_store") ? std::set<std::string>{} : function_outputs(g, *f);
            for (const FunctionParamDecl& p : f->params) {
                const auto t = call_output_type(p.kind);
                if (!t || lift_kind_off("call_output_store")) continue;
                const bool wired = std::any_of(g.data.begin(), g.data.end(), [&](const DataLink& l) { return l.from == node && l.out_port == p.name; });
                if (wired || set_by_callee.count(p.name)) ports.push_back({p.name, type_code_of(*t), *t, true});
            }
        }
    }
    return ports;
}

namespace {

// A Set Variable fed only by a Call Function's output pin, into `value`, with the variable of that output's kind;
// or a Set Function Output of that output's type, fed the same way (the call's function returns it).
std::optional<std::pair<const GraphNode*, const FunctionParamDecl*>> call_output_into(const AuthoredGraph& g, const GraphNode& n) {
    if (n.listener || n.delayinit == true) return std::nullopt;
    const auto returned = lift_kind_off("call_output_param") || !n.literals.count("output.fparam") ? std::nullopt : function_output_type(n.type);
    if (!returned && (n.type != kSetVariableType || lift_kind_off("call_output_store"))) return std::nullopt;
    if (std::any_of(g.reads.begin(), g.reads.end(), [&](const VariableRead& r) { return r.node == n.id; })) return std::nullopt;
    const DataLink* value = nullptr;
    for (const DataLink& l : g.data) {
        if (l.to != n.id) continue;
        if (value != nullptr || l.in_port != "value") return std::nullopt;
        value = &l;
    }
    const GraphNode* call = value != nullptr ? g.node(value->from) : nullptr;
    const GraphFunction* f = call != nullptr && call->type == kCallFunctionType ? find_function(g, call->variable) : nullptr;
    const GraphVariable* v = returned ? nullptr : find_variable(g, n.variable);
    if (f == nullptr || (!returned && v == nullptr)) return std::nullopt;
    for (const FunctionParamDecl& p : f->params) {
        if (p.name != value->out_port) continue;
        if (returned ? call_output_type(p.kind) == returned : p.kind == v->kind) return std::pair{call, &p};
    }
    return std::nullopt;
}

}  // namespace

std::optional<StoredCallOutput> stored_call_output(const AuthoredGraph& g, const NodeCatalog& c, const GraphNode& n) {
    const auto into = call_output_into(g, n);
    if (!into) return std::nullopt;
    const GraphNode& call = *into->first;
    const NodeTypeInfo* ce = c.find(call.type);
    if (ce == nullptr) return std::nullopt;
    const u32 call_exit = node_exits(call, *ce).front().ordinal;
    // back along the steps to the call: each store runs only after the call or after another store of its outputs
    const GraphNode* at = &n;
    for (std::size_t steps = 0; steps <= g.nodes.size(); ++steps) {
        const ExecLink* in = nullptr;
        std::size_t ins = 0;
        for (const ExecLink& l : g.links) {
            if (l.to == at->id) {
                in = &l;
                ++ins;
            }
        }
        if (ins != 1) return std::nullopt;
        if (in->from == call.id) {
            if (in->exit != call_exit) return std::nullopt;
            return StoredCallOutput{call.id, into->second};
        }
        const GraphNode* before = g.node(in->from);
        const auto prior = before != nullptr ? call_output_into(g, *before) : std::nullopt;
        if (!prior || prior->first->id != call.id) return std::nullopt;
        at = before;
    }
    return std::nullopt;
}

const FunctionParamDecl* call_vector_param(const AuthoredGraph& g, const GraphNode& n, std::string_view port) {
    const GraphFunction* f = n.type == kCallFunctionType ? find_function(g, n.variable) : nullptr;
    if (f == nullptr) return nullptr;
    for (const FunctionParamDecl& p : f->params) {
        if (p.name == port && !vector_components(p.kind).empty()) return &p;
    }
    return nullptr;
}

const FunctionParamDecl* call_vector_component(const AuthoredGraph& g, const GraphNode& n, std::string_view port) {
    if (port.size() < 3 || port[port.size() - 2] != '.') return nullptr;
    const FunctionParamDecl* p = call_vector_param(g, n, port.substr(0, port.size() - 2));
    return p != nullptr && vector_components(p->kind).find(port.back()) != std::string_view::npos ? p : nullptr;
}

namespace {

std::optional<CatalogPort> find_port(const AuthoredGraph& g, const NodeCatalog& c, u32 node, std::string_view port,
                                     bool output) {
    for (CatalogPort& p : node_ports(g, c, node)) {
        if (p.name == port && p.output == output) return std::move(p);
    }
    return std::nullopt;
}

bool is_text(PinType t) { return t == PinType::Text || t == PinType::FixedText; }

}  // namespace

// An integer into a symbol is stock's own wiring (b2's loader feeds R15NetActorToUserId's userid into
// SendEventNode's userdata); codegen sign-extends it to the symbol's 64 bits. A symbol into an actor is
// stock's too (a list of actor names picked by index, then transformed): both are the same 64 bits.
bool wire_types_fit(PinType out, PinType in) {
    return out == in || (is_text(out) && is_text(in)) || (out == PinType::Int && in == PinType::Symbol) ||
           (out == PinType::Symbol && in == PinType::Actor && !lift_kind_off("symbol_into_actor"));
}

int vector_numbers(const AuthoredGraph& g, const NodeCatalog& c, u32 node, const std::string& port, bool output) {
    const GraphNode*    n = g.node(node);
    const NodeTypeInfo* e = n ? c.find(n->type) : nullptr;
    const bool variable_node = e != nullptr && (e->role == NodeRole::GetVariable || e->role == NodeRole::SetVariable);
    const GraphVariable* v = variable_node ? find_variable(g, n->variable) : nullptr;
    if (v != nullptr && vector_variable_numbers(v->kind) != 0) return vector_variable_numbers(v->kind);
    return find_port(g, c, node, port + ".w", output) ? 4 : 3;
}

namespace {

bool takes_event(const NodeCatalog& c, const GraphNode& n) {
    const NodeTypeInfo* e = c.find(n.type);
    return e != nullptr && (e->role == NodeRole::OnEvent || e->role == NodeRole::SendEvent || e->role == NodeRole::WaitEvent);
}

// Whether `target` is upstream of `node` through data wires.
bool feeds(const AuthoredGraph& g, u32 target, u32 node) {
    std::vector<u32> stack{node};
    std::set<u32> seen;
    while (!stack.empty()) {
        const u32 at = stack.back();
        stack.pop_back();
        if (at == target) return true;
        if (!seen.insert(at).second) continue;
        for (const DataLink& l : g.data) {
            if (l.to == at) stack.push_back(l.from);
        }
    }
    return false;
}

void clear_input(AuthoredGraph& g, u32 node, std::string_view port) {
    std::erase_if(g.data, [&](const DataLink& l) { return l.to == node && l.in_port == port; });
    std::erase_if(g.reads, [&](const VariableRead& r) { return r.node == node && r.port == port; });
    if (GraphNode* n = g.node(node)) n->literals.erase(std::string(port));
}

// Why a wire no longer type-checks in `g`, or empty.
std::string wire_problem(const AuthoredGraph& g, const NodeCatalog& c, const DataLink& l) {
    const auto src = find_port(g, c, l.from, l.out_port, true);
    const auto dst = find_port(g, c, l.to, l.in_port, false);
    if (!src || !dst) {
        return "The wire from " + node_label(g, c, l.from) + " '" + l.out_port + "' into " + node_label(g, c, l.to) +
               " '" + l.in_port + "' has lost an end; delete it and wire it again.";
    }
    if (!wire_types_fit(src->type, dst->type)) {
        return node_label(g, c, l.from) + " '" + l.out_port + "' is " + std::string(pin_type_name(src->type)) + ", and " +
               node_label(g, c, l.to) + " '" + l.in_port + "' takes " + std::string(pin_type_name(dst->type)) + ".";
    }
    if (src->type == PinType::Vector && dst->type == PinType::Vector && !detail::g_mutant_vector_width_unchecked) {
        const int out_numbers = vector_numbers(g, c, l.from, l.out_port, true), in_numbers = vector_numbers(g, c, l.to, l.in_port, false);
        if (out_numbers != in_numbers) {
            return node_label(g, c, l.from) + " '" + l.out_port + "' is " + std::to_string(out_numbers) + " numbers, and " +
                   node_label(g, c, l.to) + " '" + l.in_port + "' takes " + std::to_string(in_numbers) + ".";
        }
    }
    return {};
}

}  // namespace

Edit set_delayinit(const AuthoredGraph& g, const NodeCatalog& c, u32 node, bool on) {
    const GraphNode* n = g.node(node);
    const NodeTypeInfo* e = n ? c.find(n->type) : nullptr;
    if (e == nullptr) return refuse("That node no longer exists.");
    if (e->role != NodeRole::SetVariable && !(e->role == NodeRole::Bind && !e->exits.empty())) {
        return refuse("'" + e->friendly + "' is not a step the game can delay.");
    }
    if (n->delayinit == on) return refuse_unchanged("The value is unchanged.");
    AuthoredGraph out = g;
    out.node(node)->delayinit = on;
    return accept(std::move(out));
}

bool set_variable_stores_expression(const AuthoredGraph& g, const NodeCatalog& c, u32 node) {
    const GraphNode* n = g.node(node);
    const NodeTypeInfo* e = n ? c.find(n->type) : nullptr;
    if (e == nullptr || e->role != NodeRole::SetVariable) return false;
    const GraphVariable* v = find_variable(g, n->variable);
    for (const DataLink& l : g.data) {
        if (l.to != node || (l.in_port != "value" && !(v != nullptr && is_vector_component_port(v->kind, l.in_port)))) continue;
        const GraphNode* from = g.node(l.from);
        const NodeTypeInfo* source = from ? c.find(from->type) : nullptr;
        if (source != nullptr && (source->role == NodeRole::Operator || source->is_expression)) return true;
    }
    return false;
}

bool waits_for_delayinit(const AuthoredGraph& g, const NodeCatalog& c, u32 node) {
    const GraphNode* n = g.node(node);
    if (n == nullptr) return false;
    return n->delayinit ? *n->delayinit : set_variable_stores_expression(g, c, node);
}

Edit set_node_variable(const AuthoredGraph& g, const NodeCatalog& c, u32 node, std::string_view variable) {
    const GraphNode* n = g.node(node);
    const NodeTypeInfo* e = n ? c.find(n->type) : nullptr;
    if (e == nullptr) return refuse("That node no longer exists.");
    if (e->role != NodeRole::GetVariable && e->role != NodeRole::SetVariable) {
        return refuse("'" + e->friendly + "' does not read or write a variable.");
    }
    const GraphVariable* v = find_variable(g, variable);
    if (v == nullptr) return refuse("There is no variable named '" + std::string(variable) + "'.");
    if (!value_pin_type(e->role, v->kind) && !(e->role == NodeRole::SetVariable && !variable_parts(v->kind).empty())) {
        return refuse("A " + std::string(var_kind_word(v->kind)) + " variable cannot be read or written by a node yet.");
    }
    if (n->variable == variable) return refuse_unchanged("The node already uses '" + std::string(variable) + "'.");
    AuthoredGraph out = g;
    out.node(node)->variable = std::string(variable);
    out.node(node)->literals.clear();
    std::erase_if(out.reads, [&](const VariableRead& r) { return r.node == node; });
    std::erase_if(out.data, [&](const DataLink& l) {
        return (l.from == node || l.to == node) && !wire_problem(out, c, l).empty();
    });
    return accept(std::move(out));
}

Edit connect_data(const AuthoredGraph& g, const NodeCatalog& c, u32 from, std::string_view out_port, u32 to,
                  std::string_view in_port) {
    const GraphNode* a = g.node(from);
    const GraphNode* b = g.node(to);
    if (a == nullptr || b == nullptr) return refuse("That node no longer exists.");
    if (from == to) return refuse("A node cannot feed its own input.");
    const auto src = find_port(g, c, from, out_port, true);
    if (!src) {
        const NodeTypeInfo* e = c.find(a->type);
        if (e != nullptr && e->role == NodeRole::GetVariable && a->variable.empty()) {
            return refuse("Pick the variable " + node_label(g, c, from) + " reads first.");
        }
        return refuse(node_label(g, c, from) + " has no output '" + std::string(out_port) + "'.");
    }
    const auto dst = find_port(g, c, to, in_port, false);
    if (!dst) return refuse(node_label(g, c, to) + " has no input '" + std::string(in_port) + "'.");
    const NodeTypeInfo* target = c.find(b->type);
    if (const CatalogPort* whole = target ? vector_input_of(*target, in_port) : nullptr) {
        return refuse(node_label(g, c, to) + " takes '" + std::string(in_port) + "' as a set number; wire the whole vector into '" +
                      whole->name + "' instead.");
    }
    if (takes_event(c, *b) && in_port == "event") {
        return refuse(node_label(g, c, to) + " takes its event from the list on the node, not from a wire.");
    }
    if (takes_event(c, *b) && in_port == "limit") return refuse(node_label(g, c, to) + " takes its limit as a set number, not from a wire.");
    if (takes_event(c, *b) && in_port == "once") return refuse(node_label(g, c, to) + " takes 'once' as a set value, not from a wire.");
    if (takes_event(c, *b) && c.find(a->type)->role != NodeRole::GetVariable) {
        return refuse(node_label(g, c, to) + " listens to an actor variable; wire a Get Variable into '" + std::string(in_port) + "'.");
    }
    const DataLink link{from, std::string(out_port), to, std::string(in_port)};
    if (const std::string why = wire_problem(g, c, link); !why.empty()) return refuse(why);
    if (feeds(g, to, from)) {
        return refuse(node_label(g, c, to) + " already feeds " + node_label(g, c, from) +
                      "; this wire would make a value depend on itself.");
    }
    AuthoredGraph out = g;
    clear_input(out, to, in_port);
    if (target != nullptr && target->is_expression && dst->type == PinType::Vector) {
        for (const char axis : vector_port_axes(*target, in_port, false)) out.node(to)->literals.erase(std::string(in_port) + '.' + axis);
    }
    out.data.push_back(link);
    out.rewired = out.stock_last_id != 0;
    return accept(std::move(out));
}

Edit move_node(const AuthoredGraph& g, u32 id, float x, float y) {
    AuthoredGraph out = g;
    if (GraphNode* n = out.node(id)) {
        n->x = x;
        n->y = y;
        return accept(std::move(out));
    }
    for (GraphComment& cm : out.comments) {
        if (cm.id == id) {
            cm.x = x;
            cm.y = y;
            return accept(std::move(out));
        }
    }
    for (GraphReroute& r : out.reroutes) {
        if (r.id == id) {
            r.x = x;
            r.y = y;
            return accept(std::move(out));
        }
    }
    return refuse("That node no longer exists.");
}

Edit connect_exec(const AuthoredGraph& g, const NodeCatalog& c, u32 from, u32 exit, u32 to) {
    const GraphNode* a = g.node(from);
    const GraphNode* b = g.node(to);
    if (a == nullptr || b == nullptr) return refuse("That node no longer exists.");
    const NodeTypeInfo* ea = c.find(a->type);
    const NodeTypeInfo* eb = c.find(b->type);
    if (ea == nullptr || eb == nullptr) return refuse("One end is a node type this editor does not know.");
    if (exit_of(node_exits(*a, *ea), exit) == nullptr) return refuse("'" + ea->friendly + "' has no such exit.");
    if (a->clip) return refuse("'" + ea->friendly + "' is a timeline clip: its thread ends when the clip does.");
    if (eb->is_flow) return refuse("'" + eb->friendly + "' starts the script; nothing can run into it.");
    if (is_value_node(*eb)) return refuse("'" + eb->friendly + "' is a value node; it has no execution input. Wire its output into a port instead.");
    if (from == to) return refuse("A node cannot run itself directly; put a Delay between.");
    AuthoredGraph out = g;
    std::erase_if(out.links, [&](const ExecLink& l) { return l.from == from && l.exit == exit; });
    out.links.push_back({from, exit, to});
    return accept(std::move(out));
}

static std::string_view listener_port_base(const GraphNode& n, std::string_view port);

// The vector input `port` names, or one component of, when the catalogue lists it only as numbers (`val.x`..`val.w`
// on Set Material Property Color). Empty for any other port.
static std::string split_vector_group(const NodeTypeInfo& e, std::string_view port) {
    std::string_view base = port;
    if (port.size() > 2 && port[port.size() - 2] == '.' && std::string_view("xyzw").find(port.back()) != std::string_view::npos) {
        base = port.substr(0, port.size() - 2);
    }
    const auto real_input = [&](char axis) {
        return std::ranges::any_of(e.ports, [&](const CatalogPort& p) {
            return !p.output && p.type == PinType::Real && p.name.size() == base.size() + 2 && p.name.starts_with(base) && p.name.back() == axis;
        });
    };
    if (port_of(e, base) != nullptr || !real_input('x') || !real_input('y')) return {};
    return std::string(base);
}

// Stock binds a real2/3/4 variable into such a group lane by lane (0886713b's current_teamcolor into val): one read per
// component. A wider variable gives its leading lanes, as stock's real4 into a three-number colour does.
static Edit bind_vector_group(const AuthoredGraph& g, const NodeCatalog& c, const NodeTypeInfo& e, const GraphVariable& var, u32 node,
                              const std::string& group) {
    const std::string_view lanes = vector_components(var.kind);
    std::string present;
    for (const char axis : std::string_view("xyzw")) {
        const std::string lane = group + '.' + axis;
        if (std::ranges::any_of(e.ports, [&](const CatalogPort& p) { return !p.output && p.type == PinType::Real && p.name == lane; })) present += axis;
    }
    if (lanes.empty() || var.kind == VarKind::Rotation || !lanes.starts_with(present)) {
        return refuse("'" + var.name + "' is a " + std::string(var_kind_word(var.kind)) + " variable, and " + node_label(g, c, node) + " '" + group +
                      "' takes " + std::to_string(present.size()) + " numbers (" + group + "." + present.substr(0, 1) + " to " + group + "." +
                      present.substr(present.size() - 1) + "): connect a real" + std::to_string(present.size()) + " variable, or a number variable to one of them.");
    }
    AuthoredGraph out = g;
    for (const char axis : present) {
        const std::string lane = group + '.' + axis;
        clear_input(out, node, lane);
        out.reads.push_back({var.name, node, lane, std::string(1, axis)});
    }
    return accept(std::move(out));
}

Edit connect_variable(const AuthoredGraph& g, const NodeCatalog& c, std::string_view variable, u32 node,
                      std::string_view port) {
    const GraphVariable* var = find_variable(g, variable);
    if (var == nullptr) return refuse("There is no variable named '" + std::string(variable) + "'.");
    const GraphNode* n = g.node(node);
    const NodeTypeInfo* e = n ? c.find(n->type) : nullptr;
    const std::string_view typed_port = e != nullptr && e->role == NodeRole::OnEvent ? listener_port_base(*n, port) : port;
    if (e != nullptr && (var->kind == VarKind::Real2 || var->kind == VarKind::Real3 || var->kind == VarKind::Real4 || port_of(*e, port) == nullptr)) {
        if (const std::string group = split_vector_group(*e, port); !group.empty()) return bind_vector_group(g, c, *e, *var, node, group);
    }
    const auto p = n ? find_port(g, c, node, typed_port, false) : std::nullopt;
    if (!p) return refuse("That port no longer exists.");
    if (vector_input_of(*e, port) != nullptr) {
        return refuse(node_label(g, c, node) + " takes '" + std::string(port) + "' as a set number; read the whole vector instead.");
    }
    if (takes_event(c, *n) && (typed_port == "event" || typed_port == "limit") && port != typed_port) {
        return refuse(node_label(g, c, node) + " takes each event and limit from the list on the node, not from a variable.");
    }
    if (takes_event(c, *n) && port == "event") {
        return refuse(node_label(g, c, node) + " takes its event from the list on the node, not from a variable.");
    }
    if (takes_event(c, *n) && port == "limit") return refuse(node_label(g, c, node) + " takes its limit as a set number, not from a variable.");
    if (takes_event(c, *n) && typed_port == "once") return refuse(node_label(g, c, node) + " takes 'once' as a set value, not from a variable.");
    if (!pin_type_accepts(p->type, var->kind)) {
        return refuse("'" + var->name + "' is a " + std::string(var_kind_word(var->kind)) + " variable, and " +
                      node_label(g, c, node) + " '" + p->name + "' takes " + std::string(pin_type_name(p->type)) + ".");
    }
    AuthoredGraph out = g;
    clear_input(out, node, port);
    out.reads.push_back({var->name, node, std::string(port)});
    return accept(std::move(out));
}

Edit disconnect_exec(const AuthoredGraph& g, u32 from, u32 exit) {
    AuthoredGraph out = g;
    if (std::erase_if(out.links, [&](const ExecLink& l) { return l.from == from && l.exit == exit; }) == 0) {
        return refuse("That exit is not connected.");
    }
    return accept(std::move(out));
}

struct HelperPortProblem {
    std::string_view code;
    std::string      text;   // empty: the wire is not one of these
};

// The port in the wanted direction when the helper has one (an in-out member has both), else the other one.
static const CatalogPort* helper_port(const AuthoredGraph& g, const NodeCatalog& c, u32 node, std::string_view port, bool output,
                                      const NodeTypeInfo*& helper) {
    const GraphNode* n = g.node(node);
    helper = n ? c.find(n->type) : nullptr;
    if (!helper || helper->helper_key == 0) return nullptr;
    const CatalogPort* found = nullptr;
    for (const CatalogPort& p : helper->ports) {
        if (p.name != port) continue;
        if (p.output == output) return &p;
        found = &p;
    }
    return found;
}

// A wire saved before the helper's row turned a member's direction (4.4) loads as stored; this names it.
static HelperPortProblem helper_port_problem(const AuthoredGraph& g, const NodeCatalog& c, const DataLink& l) {
    const NodeTypeInfo* helper = nullptr;
    if (const CatalogPort* into = helper_port(g, c, l.to, l.in_port, false, helper); into && into->output)
        return {kHelperPortOutputCode, helper_port_output_text(helper->friendly, l.in_port)};
    if (const CatalogPort* from = helper_port(g, c, l.from, l.out_port, true, helper); from && !from->output)
        return {kHelperPortInputCode, "'" + helper->friendly + "' reads '" + l.out_port +
                                          "' as an input, so it has no value to wire out of it. Remove this wire."};
    return {};
}

Edit remove_helper_port_output_wire(const AuthoredGraph& g, const NodeCatalog& c, const GraphRefusal& finding) {
    AuthoredGraph out = g;
    const auto wire = std::find_if(out.data.begin(), out.data.end(), [&](const DataLink& l) {
        if (finding.node != 0 && l.to != finding.node) return false;
        const HelperPortProblem p = helper_port_problem(g, c, l);
        return !p.text.empty() && p.code == finding.code && std::string_view(finding.message).ends_with(p.text);
    });
    if (wire == out.data.end()) return refuse("That wire is no longer in the graph.");
    out.data.erase(wire);
    return accept(std::move(out));
}

Edit disconnect_port(const AuthoredGraph& g, u32 node, std::string_view port) {
    AuthoredGraph out = g;
    const auto reads = std::erase_if(out.reads, [&](const VariableRead& r) {
        // a vector variable bound to a split group (`val`) reads into each of its components
        const bool lane = !r.component.empty() && r.port.size() == port.size() + 2 && r.port.starts_with(port) && r.port[port.size()] == '.';
        return r.node == node && (r.port == port || lane);
    });
    const auto wires = std::erase_if(out.data, [&](const DataLink& l) { return l.to == node && l.in_port == port; });
    if (reads + wires == 0) return refuse("That port has no variable or wire connected.");
    return accept(std::move(out));
}

static constexpr std::string_view kListenerPortBases[] = {"event", "component", "limit", "once", "actor"};

std::string listener_literal(std::string_view base, std::size_t k) {
    return k == 0 ? std::string(base) : std::string(base) + "." + std::to_string(k);
}

u64 listener_limit(const GraphNode& n, std::size_t k) {
    const auto lit = n.literals.find(listener_literal("limit", k));
    return lit == n.literals.end() ? 1 : lit->second.bits;
}

// Whether event k starts at most its limit of threads in all, ended ones included.
static bool listener_once(const GraphNode& n, std::size_t k) {
    const auto lit = n.literals.find(listener_literal("once", k));
    return lit != n.literals.end() && lit->second.bits != 0;
}

std::size_t event_count(const GraphNode& n) {
    std::size_t k = 1;
    while (n.literals.count(listener_literal("event", k))) ++k;
    return k;
}

std::string listener_port(std::size_t k, std::string_view port) {
    return (k == 0 ? std::string("listen.") : "listen." + std::to_string(k) + ".") + std::string(port);
}

// Listener k > 0 filters on its own `actor.<k>` when that is set (an Actor 0 literal is "no filter"),
// otherwise on listener 0's `actor`.
static std::string listener_actor_port(const AuthoredGraph& g, const GraphNode& n, std::size_t k) {
    std::string own = listener_literal("actor", k);
    const bool set = n.literals.count(own) || std::any_of(g.reads.begin(), g.reads.end(), [&](const VariableRead& r) { return r.node == n.id && r.port == own; }) ||
                     std::any_of(g.data.begin(), g.data.end(), [&](const DataLink& l) { return l.to == n.id && l.in_port == own; });
    return set || k == 0 ? own : std::string("actor");
}

// An On Event's "event.<k>" / "component.<k>" / "limit.<k>" / "actor.<k>" takes the type of the first listener's port.
static std::string_view listener_port_base(const GraphNode& n, std::string_view port) {
    for (const std::string_view base : kListenerPortBases) {
        for (std::size_t k = 1; k < event_count(n); ++k) {
            if (port == listener_literal(base, k)) return base;
        }
    }
    return port;
}

static bool is_switch_key(const NodeTypeInfo& e, const GraphNode& n, std::string_view port) {
    if (e.role != NodeRole::Switch) return false;
    const std::size_t cases = switch_case_count(n);
    for (std::size_t k = 0; k < cases; ++k) {
        if (port == switch_case_port(k, "key")) return true;
    }
    return false;
}

static const GraphNode* on_event_node(const AuthoredGraph& g, const NodeCatalog& c, u32 node) {
    const GraphNode* n = g.node(node);
    const NodeTypeInfo* e = n ? c.find(n->type) : nullptr;
    return e != nullptr && e->role == NodeRole::OnEvent ? n : nullptr;
}

Edit add_event(const AuthoredGraph& g, const NodeCatalog& c, u32 node) {
    const GraphNode* n = on_event_node(g, c, node);
    if (n == nullptr) return refuse("Only On Event listens for several events.");
    AuthoredGraph out = g;
    out.node(node)->literals[listener_literal("event", event_count(*n))] = Literal{PinType::Symbol, 0, {}};
    return accept(std::move(out));
}

Edit remove_event(const AuthoredGraph& g, const NodeCatalog& c, u32 node, std::size_t k) {
    const GraphNode* n = on_event_node(g, c, node);
    if (n == nullptr) return refuse("Only On Event listens for several events.");
    const std::size_t count = event_count(*n);
    if (count < 2) return refuse("On Event listens for at least one event.");
    if (k >= count) return refuse("That event is no longer on the node.");
    AuthoredGraph out = g;
    std::map<std::string, Literal>& literals = out.node(node)->literals;
    // Listeners that share listener 0's actor keep it when listener 0 goes.
    if (k == 0) {
        for (std::size_t i = 1; i < count; ++i) {
            if (listener_actor_port(g, *n, i) != "actor") continue;
            const std::string port = listener_literal("actor", i);
            if (const auto lit = n->literals.find("actor"); lit != n->literals.end()) literals[port] = lit->second;
            for (const VariableRead& r : g.reads) {
                if (r.node == node && r.port == "actor") out.reads.emplace_back(r).port = port;
            }
            for (const DataLink& l : g.data) {
                if (l.to == node && l.in_port == "actor") out.data.emplace_back(l).in_port = port;
            }
        }
    }
    for (const std::string_view base : kListenerPortBases) {
        literals.erase(listener_literal(base, k));
        clear_input(out, node, listener_literal(base, k));
        for (std::size_t i = k + 1; i < count; ++i) {
            const std::string from = listener_literal(base, i), to = listener_literal(base, i - 1);
            for (VariableRead& r : out.reads) {
                if (r.node == node && r.port == from) r.port = to;
            }
            for (DataLink& l : out.data) {
                if (l.to == node && l.in_port == from) l.in_port = to;
            }
            auto moved = literals.extract(from);
            if (moved.empty()) continue;
            moved.key() = to;
            literals.insert(std::move(moved));
        }
    }
    return accept(std::move(out));
}

Edit set_literal(const AuthoredGraph& g, const NodeCatalog& c, u32 node, std::string_view port, Literal value) {
    if (const TargetSet* set = bound_port_set(g, node, port)) {
        return refuse(std::string("SCR.SET.BOUND_PORT: this port is filled per ") +
                      (set->kind == TargetKind::RuntimeLights ? "light" : "object") + " when the map is built.");
    }
    const GraphNode* n = g.node(node);
    const NodeTypeInfo* e = n ? c.find(n->type) : nullptr;
    const std::string_view typed_port = e != nullptr && e->role == NodeRole::OnEvent ? listener_port_base(*n, port) : port;
    const auto p = e == nullptr                    ? std::nullopt
                   : is_switch_key(*e, *n, port) ? std::optional<CatalogPort>(CatalogPort{std::string(port), 2, PinType::Symbol, false})
                                                 : find_port(g, c, node, typed_port, false);
    if (!p) return refuse("That port no longer exists.");
    if (value.type != p->type) {
        return refuse(e->friendly + " '" + p->name + "' takes " + std::string(pin_type_name(p->type)) + ", not " +
                      std::string(pin_type_name(value.type)) + ".");
    }
    if (p->type == PinType::FixedText && value.text.size() > 63) {
        return refuse(e->friendly + " '" + p->name + "' holds at most 63 characters.");
    }
    AuthoredGraph out = g;
    // the game compiles such a port's literal and drops its wire; the wire stays as stock wrote it
    if (text_port_wire_ignored(g, c, *n, port)) out.node(node)->literals.erase(std::string(port));
    else clear_input(out, node, port);
    GraphNode& set = *out.node(node);
    set.literals[std::string(port)] = std::move(value);
    if (const FunctionParamDecl* vp = call_vector_component(g, *n, port)) {
        // the call passes the constant vector whole: components not set yet start at 0
        for (const char axis : vector_components(vp->kind)) set.literals.try_emplace(vp->name + "." + axis, Literal{PinType::Real, 0, {}});
    }
    if (const CatalogPort* whole = vector_input_of(*e, port)) {
        // the constant replaces a whole-vector wire; components not set yet start at 0
        std::erase_if(out.data, [&](const DataLink& l) { return l.to == node && l.in_port == whole->name; });
        for (const char axis : vector_port_axes(*e, whole->name, false)) {
            set.literals.try_emplace(whole->name + '.' + axis, Literal{PinType::Real, 0, {}});
        }
    }
    if (out == g) return refuse_unchanged("The value is unchanged.");
    return accept(std::move(out));
}

Edit rename_symbol_literals(const AuthoredGraph& g, const NodeCatalog& c, const std::unordered_map<u64, u64>& renames,
                            std::size_t& renamed) {
    renamed = 0;
    AuthoredGraph out = g;
    for (const GraphNode& n : g.nodes) {
        const NodeTypeInfo* e = c.find(n.type);
        for (const auto& [port, literal] : n.literals) {
            // a Switch's pins name its exits, not symbols
            if (e != nullptr && e->role == NodeRole::Switch && port != "value" && !is_switch_key(*e, n, port)) continue;
            const auto to = literal.type == PinType::Symbol ? renames.find(literal.bits) : renames.end();
            if (to == renames.end()) continue;
            Literal value = literal;
            value.bits = to->second;
            Edit step = set_literal(out, c, n.id, port, std::move(value));
            if (!step.graph) return step;
            out = std::move(*step.graph);
            ++renamed;
        }
    }
    return accept(std::move(out));
}

u64 variable_key(const GraphVariable& v) { return v.hash != 0 ? v.hash : static_cast<u64>(rad_hash(v.name)); }

const GraphVariable* other_variable_keyed(const AuthoredGraph& g, u64 key, std::string_view name) {
    if (g_mutant_shared_key_unchecked) return nullptr;
    const auto v = std::find_if(g.variables.begin(), g.variables.end(), [&](const GraphVariable& x) { return x.name != name && variable_key(x) == key; });
    return v == g.variables.end() ? nullptr : &*v;
}

Edit add_variable(const AuthoredGraph& g, std::string_view name, VarKind kind) {
    if (!is_identifier(name)) {
        return refuse("A variable name uses letters, digits and '_' and does not start with a digit.");
    }
    if (!var_kind_authorable_per_instance(kind)) {
        return refuse("A " + std::string(var_kind_name(kind)) + " variable cannot be stored by the game's script table.");
    }
    for (const GraphVariable& v : g.variables) {
        if (v.name == name) return refuse("There is already a variable named '" + std::string(name) + "'.");
    }
    if (const GraphVariable* kept = other_variable_keyed(g, static_cast<u64>(rad_hash(name)), name)) {
        return refuse("'" + kept->name + "' was named '" + std::string(name) + "' before and the game still knows it by that name. Pick another name.");
    }
    AuthoredGraph out = g;
    out.variables.push_back({std::string(name), kind});
    return accept(std::move(out));
}

Edit remove_variable(const AuthoredGraph& g, std::string_view name) {
    AuthoredGraph out = g;
    if (std::erase_if(out.variables, [&](const GraphVariable& v) { return v.name == name; }) == 0) {
        return refuse("There is no variable named '" + std::string(name) + "'.");
    }
    std::erase_if(out.reads, [&](const VariableRead& r) { return r.variable == name; });
    for (GraphNode& n : out.nodes) {
        if (n.variable != name) continue;
        n.variable.clear();
        n.literals.clear();
        std::erase_if(out.data, [&](const DataLink& l) { return l.from == n.id || (l.to == n.id && l.in_port == "value"); });
    }
    return accept(std::move(out));
}

Edit set_variable_text(const AuthoredGraph& g, std::string_view name, std::string_view text) {
    AuthoredGraph out = g;
    const auto v = std::find_if(out.variables.begin(), out.variables.end(), [&](const GraphVariable& x) { return x.name == name; });
    if (v == out.variables.end()) return refuse("There is no variable named '" + std::string(name) + "'.");
    if (v->kind != VarKind::String) return refuse("Only a text variable starts with a text.");
    if (text.size() > kMaxVariableText) {
        return refuse("A text variable holds at most " + std::to_string(kMaxVariableText) + " characters.");
    }
    if (text.find('\0') != std::string_view::npos) return refuse("A text variable's starting text cannot hold a NUL.");
    if (text.empty()) {
        v->initial_text.reset();
    } else {
        v->initial_text = std::string(text);
    }
    return accept(std::move(out));
}

Edit add_comment(const AuthoredGraph& g, std::string_view text, float x, float y, float w, float h) {
    AuthoredGraph out = g;
    out.comments.push_back({out.next_id(), std::string(text), x, y, w, h});
    return accept(std::move(out));
}

Edit set_comment(const AuthoredGraph& g, GraphComment comment) {
    AuthoredGraph out = g;
    for (GraphComment& cm : out.comments) {
        if (cm.id != comment.id) continue;
        if (cm == comment) return refuse_unchanged("The comment is unchanged.");
        cm = std::move(comment);
        return accept(std::move(out));
    }
    return refuse("That comment no longer exists.");
}

Edit remove_comment(const AuthoredGraph& g, u32 id) {
    AuthoredGraph out = g;
    if (std::erase_if(out.comments, [&](const GraphComment& cm) { return cm.id == id; }) == 0) {
        return refuse("That comment no longer exists.");
    }
    return accept(std::move(out));
}

const model::Actor* referenced_actor(const model::Document& doc, const Literal& lit) {
    if (lit.type != PinType::Actor || lit.bits == 0 || lit.bits > 0xFFFFFFFFull || lit.external) return nullptr;
    return model::find_actor(doc, static_cast<ActorId>(static_cast<u32>(lit.bits)));
}

std::optional<u64> lowered_actor(const model::Document& doc, const Literal& lit) {
    if (lit.game_none) return kMissingActor;
    const model::Actor* a = lit.external ? nullptr : referenced_actor(doc, lit);
    if (a == nullptr && !lit.external) return std::nullopt;
    const u64 nodeid = a != nullptr ? static_cast<u64>(a->nodeid) : lit.bits;
    return lit.text.empty() ? nodeid : kept_state_name(nodeid, lit.text);
}

u64 kept_state_name(u64 nodeid, std::string_view state) {
    char object[18];
    std::snprintf(object, sizeof object, "%016llx/", static_cast<unsigned long long>(nodeid));
    return static_cast<u64>(rad_hash(object + std::string(state)));
}

bool keeps_state(const GraphNode& node) {
    const auto name = node.literals.find("name");
    return name != node.literals.end() && name->second.type == PinType::Actor;
}

bool waits_for_kept_state(const AuthoredGraph& g, u32 node) {
    const GraphNode* waits = g.node(node);
    if (waits == nullptr || waits->type != kWaitUntilType) return false;
    std::vector<u32> feeds{node};
    for (std::size_t i = 0; i < feeds.size(); ++i) {
        for (const DataLink& d : g.data) {
            if (d.to == feeds[i] && std::ranges::find(feeds, d.from) == feeds.end()) feeds.push_back(d.from);
        }
    }
    return std::ranges::any_of(feeds, [&](u32 id) { return g.node(id) != nullptr && keeps_state(*g.node(id)); });
}

AuthoredGraph with_kept_state_names(AuthoredGraph g) {
    for (GraphNode& n : g.nodes) {
        if (!keeps_state(n)) continue;
        Literal& name = n.literals.at("name");
        name = Literal{PinType::Symbol, name.text.empty() ? name.bits : kept_state_name(name.bits, name.text), {}};
    }
    return g;
}

namespace {

template <class Remap>
AuthoredGraph remap_actor_refs(AuthoredGraph g, Remap remap) {
    for (GraphNode& n : g.nodes) {
        for (auto& [port, lit] : n.literals) {
            if (lit.type == PinType::Actor && lit.bits != 0 && lit.bits != kMissingActor && !lit.game_none && !lit.external) lit.bits = remap(lit);
        }
    }
    for (TargetSet& s : g.target_sets) {
        for (ObjectRow& r : s.rows) {
            Literal& lit = r.actor;
            if (lit.type == PinType::Actor && lit.bits != 0 && lit.bits != kMissingActor && !lit.game_none && !lit.external) lit.bits = remap(lit);
        }
    }
    return g;
}

}  // namespace

AuthoredGraph actor_refs_to_nodeids(AuthoredGraph g, const model::Document& doc) {
    return remap_actor_refs(std::move(g), [&](const Literal& lit) {
        const model::Actor* a = referenced_actor(doc, lit);
        return a ? static_cast<u64>(a->nodeid) : kMissingActor;
    });
}

AuthoredGraph actor_refs_from_nodeids(AuthoredGraph g, const model::Document& doc) {
    return remap_actor_refs(std::move(g), [&](const Literal& lit) {
        const model::Actor* a = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(lit.bits));
        return a ? static_cast<u64>(static_cast<u32>(a->id)) : kMissingActor;
    });
}

const std::vector<CatalogExit>& node_exits(const GraphNode& n, const NodeTypeInfo& e) { return n.exits.empty() ? e.exits : n.exits; }

namespace {

constexpr u64 kMaxFlowOutputs = 4096;   // codegen's bound on a Shuffle's dealt order and a Random's draw

// A Shuffle's or Random's 'outputs' as lower() passes it: unset, every exit the node has.
u64 flow_outputs(const GraphNode& n, const NodeTypeInfo& e) {
    if (const auto it = n.literals.find("outputs"); it != n.literals.end()) return it->second.bits;
    u64 exits = 0;
    for (const CatalogExit& x : node_exits(n, e)) exits = std::max<u64>(exits, x.ordinal + 1);
    return exits;
}

}  // namespace

std::size_t switch_case_count(const GraphNode& n) {
    std::size_t cases = 0;
    while (n.literals.count(switch_case_port(cases, "key"))) ++cases;
    return cases;
}

static const NodeTypeInfo* switch_type(const AuthoredGraph& g, const NodeCatalog& c, u32 node) {
    const GraphNode* n = g.node(node);
    const NodeTypeInfo* e = n ? c.find(n->type) : nullptr;
    return e != nullptr && e->role == NodeRole::Switch ? e : nullptr;
}

Edit add_switch_case(const AuthoredGraph& g, const NodeCatalog& c, u32 node) {
    const NodeTypeInfo* e = switch_type(g, c, node);
    if (e == nullptr) return refuse("Only a Switch has cases.");
    AuthoredGraph out = g;
    GraphNode& n = *out.node(node);
    if (n.exits.empty()) n.exits = e->exits;
    u32 ordinal = 0;
    for (const CatalogExit& x : n.exits) ordinal = std::max(ordinal, x.ordinal + 1);
    u64 pin = static_cast<u64>(rad_hash("case." + std::to_string(ordinal)));
    while (std::any_of(n.exits.begin(), n.exits.end(), [&](const CatalogExit& x) { return x.name_hash == pin; })) ++pin;
    n.exits.push_back({ordinal, pin});
    if (!n.literals.count("default")) n.literals["default"] = Literal{PinType::Symbol, n.exits.front().name_hash, {}};
    const std::size_t k = switch_case_count(n);
    n.literals[switch_case_port(k, "key")] = Literal{PinType::Symbol, 0, {}};
    n.literals[switch_case_port(k, "pin")] = Literal{PinType::Symbol, pin, {}};
    return accept(std::move(out));
}

Edit remove_switch_case(const AuthoredGraph& g, const NodeCatalog& c, u32 node, std::size_t k) {
    const NodeTypeInfo* e = switch_type(g, c, node);
    if (e == nullptr) return refuse("Only a Switch has cases.");
    const std::size_t count = switch_case_count(*g.node(node));
    if (k >= count) return refuse("That case is no longer on the Switch.");
    AuthoredGraph out = g;
    GraphNode& n = *out.node(node);
    const u64 pin = n.literals.at(switch_case_port(k, "pin")).bits;
    for (const std::string_view field : {std::string_view("key"), std::string_view("pin")}) {
        n.literals.erase(switch_case_port(k, field));
        for (std::size_t i = k + 1; i < count; ++i) {
            auto moved = n.literals.extract(switch_case_port(i, field));
            moved.key() = switch_case_port(i - 1, field);
            n.literals.insert(std::move(moved));
        }
    }
    bool still_named = false;
    for (const auto& [port, literal] : n.literals) {
        if ((port == "default" || port.ends_with(".pin")) && literal.bits == pin) still_named = true;
    }
    if (n.exits.empty()) n.exits = e->exits;
    const auto exit = std::find_if(n.exits.begin(), n.exits.end(), [&](const CatalogExit& x) { return x.name_hash == pin; });
    if (!still_named && exit != n.exits.end() && n.exits.size() > 1) {
        const u32 ordinal = exit->ordinal;
        n.exits.erase(exit);
        std::erase_if(out.links, [&](const ExecLink& l) { return l.from == node && l.exit == ordinal; });
    }
    return accept(std::move(out));
}

Edit set_switch_exit(const AuthoredGraph& g, const NodeCatalog& c, u32 node, std::optional<std::size_t> k, u32 ordinal) {
    const NodeTypeInfo* e = switch_type(g, c, node);
    if (e == nullptr) return refuse("Only a Switch has cases.");
    const GraphNode& n = *g.node(node);
    if (k && *k >= switch_case_count(n)) return refuse("That case is no longer on the Switch.");
    const std::vector<CatalogExit>& exits = node_exits(n, *e);
    const auto exit = std::find_if(exits.begin(), exits.end(), [&](const CatalogExit& x) { return x.ordinal == ordinal; });
    if (exit == exits.end()) return refuse("The Switch has no such exit.");
    AuthoredGraph out = g;
    out.node(node)->literals[k ? switch_case_port(*k, "pin") : std::string("default")] = Literal{PinType::Symbol, exit->name_hash, {}};
    if (out == g) return refuse_unchanged("The value is unchanged.");
    return accept(std::move(out));
}

bool text_port_wire_ignored(const AuthoredGraph& g, const NodeCatalog& c, const GraphNode& n, std::string_view port) {
    const NodeTypeInfo* e = c.find(n.type);
    if (e == nullptr || std::none_of(e->ports.begin(), e->ports.end(), [&](const CatalogPort& p) {
            return !p.output && p.type == PinType::Text && p.name == port;
        })) {
        return false;
    }
    if (n.literals.contains(std::string(port) + ".accessor")) return false;
    if (std::any_of(g.reads.begin(), g.reads.end(), [&](const VariableRead& r) { return r.node == n.id && r.port == port; })) return true;
    return std::any_of(g.data.begin(), g.data.end(), [&](const DataLink& l) {
        if (l.to != n.id || l.in_port != port) return false;
        const GraphNode* from = g.node(l.from);
        return from != nullptr && from->type == kGetVariableType;
    });
}

std::vector<GraphRefusal> graph_warnings(const AuthoredGraph& g, const NodeCatalog* c) {
    std::vector<GraphRefusal> out;
    for (const GraphNode& n : g.nodes) {
        const NodeTypeInfo* e = c != nullptr ? c->find(n.type) : nullptr;
        for (std::size_t i = 0; e != nullptr && i < e->ports.size(); ++i) {
            const CatalogPort& p = e->ports[i];
            if (p.type == PinType::Text && text_port_wire_ignored(g, *c, n, p.name)) {
                out.push_back({n.id, "SCR.CHECK.TEXT_PORT_WIRE_IGNORED",
                               "'" + p.name + "': the game's compiler uses this port's literal; the wire has no effect"});
            }
        }
        if (e != nullptr && (e->role == NodeRole::Shuffle || e->role == NodeRole::Random) && !detail::g_mutant_flow_exits_unwarned) {
            const u64 outputs = flow_outputs(n, *e);
            std::set<u32> wired;
            for (const ExecLink& l : g.links) {
                if (l.from == n.id) wired.insert(l.exit);
            }
            const auto past = static_cast<std::size_t>(std::count_if(wired.begin(), wired.end(), [&](u32 x) { return x >= outputs; }));
            const std::size_t within = wired.size() - past;
            const std::string label = node_label(g, *c, n.id);
            if (past > 0) {
                out.push_back({n.id, "SCR.CHECK.FLOW_EXIT_PAST_OUTPUTS",
                               label + " has " + std::to_string(past) + " wired exit(s) at or past its " + std::to_string(outputs) +
                                   " 'outputs', so they never run; raise 'outputs' or unwire them."});
            }
            if (outputs >= 1 && outputs <= kMaxFlowOutputs && within < outputs) {
                out.push_back({n.id, "SCR.CHECK.FLOW_EXIT_EMPTY",
                               label + " picks 1 of " + std::to_string(outputs) + " 'outputs' but only " + std::to_string(within) +
                                   " are wired; a pick that lands on an unwired one runs nothing."});
            }
        }
        if (n.type != "TeleportNode") continue;
        const auto given = [&](std::string_view port) {
            const auto lit = n.literals.find(std::string(port));
            const bool literal = lit != n.literals.end() && (lit->second.bits != 0 || !lit->second.text.empty());
            return literal
                || std::any_of(g.data.begin(), g.data.end(), [&](const DataLink& l) { return l.to == n.id && l.in_port == port; })
                || std::any_of(g.reads.begin(), g.reads.end(), [&](const VariableRead& r) { return r.node == n.id && r.port == port; });
        };
        // Mode 0 (the default) resolves `targetlocator` by name; L7 logged "couldn't find a locator named ''".
        if (!given("mode") && !given("targetlocator")) {
            out.push_back({n.id, "SCR.CHECK.TELEPORT_NO_TARGET", "Teleport has no target: pick a locator or switch mode to Position"});
        }
    }
    return out;
}

namespace {

bool is_latent(const NodeTypeInfo* e) {
    return e != nullptr && std::find(std::begin(kLatentNodeTypes), std::end(kLatentNodeTypes), e->name) != std::end(kLatentNodeTypes);
}

// A node on an exec cycle that passes through no latent node, or nullopt. Links out of a latent node
// resume on a later frame, so they are dropped before the cycle search.
std::optional<u32> zero_latency_cycle(const AuthoredGraph& g, const NodeCatalog& c) {
    std::map<u32, std::vector<u32>> next;
    for (const ExecLink& l : g.links) {
        const GraphNode* from = g.node(l.from);
        if (from != nullptr && !is_latent(c.find(from->type))) next[l.from].push_back(l.to);
    }
    enum : u8 { Unseen, Open, Done };
    std::map<u32, u8> state;
    for (const auto& [root, unused] : next) {
        if (state[root] != Unseen) continue;
        std::vector<std::pair<u32, std::size_t>> stack{{root, 0}};
        state[root] = Open;
        while (!stack.empty()) {
            auto& [at, child] = stack.back();
            const auto out = next.find(at);
            if (out == next.end() || child == out->second.size()) {
                state[at] = Done;
                stack.pop_back();
                continue;
            }
            const u32 to = out->second[child++];
            if (state[to] == Open) return to;
            if (state[to] == Unseen) {
                state[to] = Open;
                stack.push_back({to, 0});
            }
        }
    }
    return std::nullopt;
}

// A Set Variable whose value is an actor literal (or the game's no object); a zero literal names none.
bool set_actor_literal(const GraphNode& n, const GraphVariable& v) {
    if (v.kind != VarKind::Actor || lift_kind_off("export_actor_const_store")) return false;
    const auto lit = n.literals.find("value");
    return lit != n.literals.end() && lit->second.type == PinType::Actor && lit->second.bits != 0;
}

}  // namespace

namespace detail {
bool g_mutant_function_needs_entry = false;   // must-fail lever: a function that starts nowhere is refused
}

std::vector<GraphRefusal> unsupported_constructs(const AuthoredGraph& g, const NodeCatalog& c, const model::Document& doc) {
    if (const auto game = without_server_inputs(g, c)) return unsupported_constructs(*game, c, doc);
    std::vector<GraphRefusal> out;
    std::map<u32, int> entry_owners;
    std::set<std::string_view> function_names;
    for (const GraphFunction& f : g.functions) {
        if (!function_names.insert(f.name).second) {
            out.push_back({f.entry, "SCR.GRAPH.FUNCTION_NAME", "Two script functions are named '" + f.name + "'; rename one."});
        }
        // Entry 0: a function stock declares and starts nowhere; a call to it runs no step of this script.
        if (f.entry == 0 && !detail::g_mutant_function_needs_entry) continue;
        const GraphNode* entry = g.node(f.entry);
        if (entry == nullptr || entry->type != kFunctionEntryType) {
            out.push_back({f.entry, "SCR.GRAPH.FUNCTION_ENTRY",
                           "Script function '" + f.name + "' has no Function node; add one and wire it to the function's first step."});
        } else {
            ++entry_owners[f.entry];
        }
    }
    // The engine's Add refuses this itself ("Cannot network add ... without duration!", a ScriptError).
    for (const GraphNode& n : g.nodes) {
        if (n.type != kPropertyModifierAddType) continue;
        const auto literal_true = [&](const char* port) {
            if (std::ranges::any_of(g.data, [&](const DataLink& d) { return d.to == n.id && d.in_port == port; })) return std::optional<bool>{};
            const auto it = n.literals.find(port);
            return std::optional<bool>{it != n.literals.end() && it->second.bits != 0};
        };
        const std::optional<bool> network = literal_true("network");
        const std::optional<bool> timed   = literal_true("hasduration");
        if (network == true && timed == false) {
            out.push_back({n.id, "SCR.GRAPH.NETWORK_ADD_NO_DURATION",
                           "The Property Modifier Add node is networked (network) but has no duration (hasduration); the game refuses a "
                           "networked add without a duration with a script error. Turn on hasduration and set duration, or turn off network."});
        }
    }
    for (const GraphVariable& v : g.variables) {
        if (!v.initial_text) continue;
        const std::string& t = *v.initial_text;
        if (v.kind != VarKind::String || v.initial || t.empty() || t.size() > kMaxVariableText || t.find('\0') != std::string::npos) {
            out.push_back({0, "SCR.GRAPH.VARIABLE_TEXT",
                           "Variable '" + v.name + "' has a starting text only a text variable of at most " +
                               std::to_string(kMaxVariableText) + " characters can hold."});
        }
    }
    for (const GraphVariable& v : g.variables) {
        if (!v.initial_vector) continue;
        if (v.initial || v.initial_text || v.initial_vector->empty() || v.initial_vector->size() != initial_bytes_size(v.kind)) {
            out.push_back({0, "SCR.GRAPH.VARIABLE_VECTOR",
                           "Variable '" + v.name + "' has starting lanes only a real2, real3 or real4 variable of that width can hold."});
        }
    }
    const auto fed = [&](u32 node, std::string_view port) {
        return std::any_of(g.data.begin(), g.data.end(), [&](const DataLink& l) { return l.to == node && l.in_port == port; }) ||
               std::any_of(g.reads.begin(), g.reads.end(), [&](const VariableRead& r) { return r.node == node && r.port == port; });
    };
    for (const PlayLink& p : g.plays) {
        const GraphNode* from = g.node(p.from);
        if (from == nullptr || from->type != kPlayTimelineType || g.node(p.to) == nullptr) {
            out.push_back({p.from, "SCR.GRAPH.PLAYS", "A 'plays' link joins a node that is gone or is not a Play Timeline."});
        }
    }
    for (const GraphEntryFold& f : g.entry_folds) {
        if (g.node(f.on_event) == nullptr || g.node(f.target) == nullptr) {
            out.push_back({f.on_event, "SCR.GRAPH.STALE_REF", "A listener start ('listenat') names a node that is gone."});
        }
    }
    for (const GraphOperatorOrder& a : g.operator_orders) {
        if (g.node(a.node) == nullptr) {
            out.push_back({a.node, "SCR.GRAPH.STALE_REF", "A stock operator order names a node that is gone."});
        }
    }
    // An imported graph whose stock script shipped with no entry runs nothing, exactly as stock does.
    bool has_entry = !g.functions.empty() || !g.raw_functions.empty() || (g.entry_order && g.entry_order->empty());
    for (const GraphNode& n : g.nodes) {
        if (n.raw) {
            // A stock listener thread may start at the node itself (its listen.event).
            const auto& values = n.raw->node.port_values;
            has_entry |= n.raw->node.type_class == "FLOW_AUTORUN" || n.raw->node.type_class == "FLOW_ONEVENT" ||
                         std::any_of(values.begin(), values.end(), [](const auto& p) { return p.first == "listen.event"; });
            continue;
        }
        const NodeTypeInfo* e = c.find(n.type);
        if (e == nullptr) {
            out.push_back({n.id, "SCR.GRAPH.UNKNOWN_TYPE", "Node " + std::to_string(n.id) + " is of type '" + n.type +
                                                               "', which this editor's catalogue does not have."});
            continue;
        }
        has_entry |= e->is_flow;
        if (!e->unsupported.empty()) {
            out.push_back({n.id, "SCR.GRAPH.NODE_UNSUPPORTED", node_label(g, c, n.id) + ": " + e->unsupported + " " + std::string(kUncompilableNote)});
        }
        if (n.clip) {
            if (std::string why = clip_problem(g, c, n, *n.clip); !why.empty()) out.push_back({n.id, "SCR.GRAPH.CLIP", std::move(why)});
        }
        if (e->role == NodeRole::PlayTimeline) {
            const auto plays = std::count_if(g.plays.begin(), g.plays.end(), [&](const PlayLink& p) { return p.from == n.id; });
            if (plays == 0 || plays > 64) {
                out.push_back({n.id, "SCR.GRAPH.PLAYS", node_label(g, c, n.id) + " must play 1 to 64 clips; drag its 'plays' pin to each clip."});
            }
        }
        if (keeps_state(n) && n.literals.at("name").bits == 0) {
            out.push_back({n.id, "SCR.GRAPH.ACTOR_MISSING", node_label(g, c, n.id) + " -> 'name' keeps the state of an object, and none is picked. Pick the same object as in the other steps."});
        }
        for (const auto& [port, lit] : n.literals) {
            if (lit.type != PinType::Actor || lit.bits == 0 || lowered_actor(doc, lit)) continue;
            out.push_back({n.id, "SCR.GRAPH.ACTOR_MISSING",
                           node_label(g, c, n.id) + " -> '" + port + "' points at an object that was deleted. "
                           "Pick the object again with 'Use selected', or undo the delete."});
        }
        const std::string label = node_label(g, c, n.id);
        if (e->role == NodeRole::SetVariable && n.literals.contains("value.fparam") &&
            (fed(n.id, "value") || n.literals.contains("value"))) {
            out.push_back({n.id, "SCR.GRAPH.SET_PARAMETER",
                           label + " sets its variable from the function's parameter and from 'value' too; keep one."});
        }
        switch (e->role) {
            case NodeRole::OnEvent:
            case NodeRole::SendEvent:
            case NodeRole::WaitEvent: {
                const std::size_t events = e->role == NodeRole::OnEvent ? event_count(n) : 1;
                for (std::size_t k = 0; k < events; ++k) {
                    const auto ev = n.literals.find(listener_literal("event", k));
                    if (ev != n.literals.end() && ev->second.bits != 0) continue;
                    if (e->role == NodeRole::SendEvent && fed(n.id, "event")) continue;
                    out.push_back({n.id, "SCR.GRAPH.NO_EVENT",
                                   label + (k == 0 ? " has no event; pick one from the list on the node."
                                                   : " lists an event left unpicked; pick one or remove the row.")});
                    break;
                }
                for (std::size_t k = 0; e->role == NodeRole::OnEvent && k < events; ++k) {
                    const i64 limit = static_cast<i64>(listener_limit(n, k));
                    if (limit >= 1 && limit <= static_cast<i64>(kMaxListenLimit)) continue;
                    out.push_back({n.id, "SCR.GRAPH.LISTEN_LIMIT",
                                   label + " lets " + std::to_string(limit) + " threads run at once; set a limit from 1 to " +
                                       std::to_string(kMaxListenLimit) + "."});
                }
                if (e->role == NodeRole::OnEvent && fed(n.id, "limit")) {
                    out.push_back({n.id, "SCR.GRAPH.LISTEN_LIMIT", label + " -> 'limit' is wired; it takes a set number only."});
                }
                for (const DataLink& l : g.data) {
                    if (e->role != NodeRole::SendEvent || l.to != n.id || l.in_port != "actor" ||
                        (!g.node(l.from)->raw && c.find(g.node(l.from)->type)->role == NodeRole::GetVariable))
                        continue;
                    out.push_back({n.id, "SCR.GRAPH.SEND_ACTOR", label + " -> 'actor' is computed; Send Event takes an actor variable."});
                }
                break;
            }
            case NodeRole::Branch:
            case NodeRole::WaitUntil:
                if (!fed(n.id, "condition") && !n.literals.count("condition.fparam")) {
                    out.push_back({n.id, "SCR.GRAPH.NO_CONDITION",
                                   label + " has nothing on 'condition'; wire a true/false value or a variable into it."});
                }
                if (fed(n.id, "negate")) {
                    out.push_back({n.id, "SCR.GRAPH.NEGATE_WIRED", label + " -> 'negate' is wired; it takes a set true/false value only."});
                }
                break;
            case NodeRole::Switch: {
                if (!fed(n.id, "value") && !n.literals.count("value.fparam")) {
                    out.push_back({n.id, "SCR.GRAPH.NO_VALUE", label + " has nothing on 'value'; drag a symbol variable onto it."});
                }
                const std::vector<CatalogExit>& exits = node_exits(n, *e);
                const auto is_exit = [&](const std::string& port) {
                    const auto it = n.literals.find(port);
                    return it != n.literals.end() &&
                           std::any_of(exits.begin(), exits.end(), [&](const CatalogExit& x) { return x.name_hash == it->second.bits; });
                };
                const std::size_t cases = switch_case_count(n);
                bool pins_ok = cases > 0 && is_exit("default");
                for (std::size_t i = 0; i < cases && pins_ok; ++i) pins_ok = is_exit(switch_case_port(i, "pin"));
                if (!pins_ok) {
                    out.push_back({n.id, "SCR.GRAPH.SWITCH_PIN", label + " needs at least one case, and every case and the default must leave by one of its exits."});
                }
                break;
            }
            case NodeRole::FunctionEntry:
                if (entry_owners[n.id] != 1) {
                    out.push_back({n.id, "SCR.GRAPH.FUNCTION_ENTRY", label + " starts " + std::to_string(entry_owners[n.id]) +
                                                                         " script functions; it must start exactly one."});
                }
                break;
            case NodeRole::ForLoop: {
                const auto count = n.literals.find("count");
                if (!fed(n.id, "count") && (count == n.literals.end() || count->second.bits > 0x7fffffffu)) {
                    out.push_back({n.id, "SCR.GRAPH.FOR_COUNT", label + " needs a 'count': a number from 0 to 2147483647, or a wire."});
                }
                break;
            }
            case NodeRole::Limit:
            case NodeRole::Join: {
                const auto count = n.literals.find("count");
                if (fed(n.id, "count") || count == n.literals.end() || count->second.bits == 0 || count->second.bits > 0x7fffffffu) {
                    out.push_back({n.id, "SCR.GRAPH.JOIN_COUNT", label + " needs a 'count' typed in: a number from 1 to 2147483647."});
                }
                break;
            }
            case NodeRole::Shuffle:
            case NodeRole::Random: {
                if (detail::g_mutant_flow_outputs_unchecked) break;
                for (const char* port : {"outputs", "reshuffle"}) {
                    if (fed(n.id, port)) {
                        out.push_back({n.id, "SCR.GRAPH.FLOW_OUTPUTS", label + " -> '" + port + "' is wired; it takes a set value only."});
                    }
                }
                const u64 outputs = flow_outputs(n, *e);
                const auto reshuffle = n.literals.find("reshuffle");
                const bool reshuffles = e->role == NodeRole::Shuffle && reshuffle != n.literals.end() && reshuffle->second.bits != 0;
                if (outputs == 0 || outputs > kMaxFlowOutputs) {
                    out.push_back({n.id, "SCR.GRAPH.FLOW_OUTPUTS", label + " needs 'outputs' typed in: a number from 1 to " +
                                                                       std::to_string(kMaxFlowOutputs) + "."});
                } else if (reshuffles && outputs < 2) {
                    out.push_back({n.id, "SCR.GRAPH.FLOW_OUTPUTS", label + " has Reshuffle on, which needs at least 2 'outputs'."});
                }
                break;
            }
            case NodeRole::CallExternal: {
                if (!fed(n.id, "actor") && !n.literals.count("actor") && !n.literals.count("actor.fparam") &&
                    !n.literals.count("actor.nodefparam")) {
                    out.push_back({n.id, "SCR.GRAPH.NO_ACTOR", label + " has no actor; pick one, or drag an actor variable onto 'actor'."});
                }
                const auto fn = n.literals.find("function");
                if (fn == n.literals.end() || fn->second.bits == 0 || fn->second.bits == ~u64{0}) {
                    out.push_back({n.id, "SCR.GRAPH.NO_FUNCTION", label + " names no function; set 'function' to the function's name."});
                }
                const auto waits = n.literals.find("wait");
                for (const VariableRead& r : g.reads) {
                    if (r.node != n.id || !parse_external_out_port(r.port) || (waits != n.literals.end() && waits->second.bits != 0)) continue;
                    out.push_back({n.id, "SCR.GRAPH.CALL_OUTPUT", label + " copies '" + r.port + "' into '" + r.variable +
                                                                      "' but does not wait for the call; turn 'wait' on."});
                }
                for (const DataLink& l : g.data) {
                    if (l.to == n.id && parse_external_out_port(l.in_port)) {
                        out.push_back({n.id, "SCR.GRAPH.CALL_OUTPUT", label + " -> '" + l.in_port + "' is an output; drag the variable it is copied into onto it."});
                        continue;
                    }
                    if (l.to != n.id || parse_external_arg_port(l.in_port) || !external_vector_arg(l.in_port).empty() ||
                        (!g.node(l.from)->raw && c.find(g.node(l.from)->type)->role == NodeRole::GetVariable)) continue;
                    // the actor an engine expression's output computes, through the call's own actor accessor
                    if (l.in_port == "actor" && !g.node(l.from)->raw && c.find(g.node(l.from)->type)->is_expression) continue;
                    out.push_back({n.id, "SCR.GRAPH.CALL_ARGUMENT", label + " -> '" + l.in_port + "' is computed; the call takes a value or a variable."});
                }
                break;
            }
            case NodeRole::CallFunction:
                if (find_function(g, n.variable) == nullptr) {
                    out.push_back({n.id, "SCR.GRAPH.NO_FUNCTION", label + " calls no function; pick one on the node."});
                }
                // A computed argument runs through the call's own params accessor, which passes numbers,
                // flags, symbols and vectors; a text parameter takes a value, a variable or the caller's parameter.
                for (const DataLink& l : g.data) {
                    if (l.to != n.id || (!g.node(l.from)->raw && c.find(g.node(l.from)->type)->role == NodeRole::GetVariable)) continue;
                    if (!g.node(l.from)->raw && (call_vector_param(g, n, l.in_port) != nullptr || call_vector_component(g, n, l.in_port) != nullptr)) continue;
                    const GraphFunction* f = find_function(g, n.variable);
                    const auto p = f ? std::find_if(f->params.begin(), f->params.end(), [&](const FunctionParamDecl& d) { return d.name == l.in_port; })
                                     : std::vector<FunctionParamDecl>::const_iterator{};
                    if (f != nullptr && p != f->params.end() && detail::param_kind(p->kind) != nullptr && !g.node(l.from)->raw) continue;
                    out.push_back({n.id, "SCR.GRAPH.CALL_ARGUMENT", label + " -> '" + l.in_port +
                                                                        "' is computed as a value the call cannot pass."});
                }
                break;
            case NodeRole::SetVariableByName:
                if (fed(n.id, "value")) {
                    out.push_back({n.id, "SCR.GRAPH.SET_BY_NAME", label + " -> 'value' is wired; it takes a set value only."});
                }
                if (!fed(n.id, "name") && !n.literals.count("name") && !n.literals.count("name.fparam")) {
                    out.push_back({n.id, "SCR.GRAPH.SET_BY_NAME", label + " has no name; wire the name of the variable it sets into 'name'."});
                }
                if (std::ranges::none_of(g.variables, [](const GraphVariable& v) { return v.kind == VarKind::Flag; })) {
                    out.push_back({n.id, "SCR.GRAPH.SET_BY_NAME", label + " picks among the script's yes/no variables, and it has none; add one."});
                }
                break;
            case NodeRole::SetParam:
                if (!n.literals.count("output.fparam")) {
                    out.push_back({n.id, "SCR.GRAPH.NO_VARIABLE", label + " sets no function output; pick the text output it sets."});
                } else if (const VectorFunctionOutput* vector = vector_function_output(n.type)) {
                    const std::string_view axes = vector_components(vector->kind);
                    const bool every_component = std::all_of(axes.begin(), axes.end(), [&](char axis) {
                        const std::string port = std::string("value.") + axis;
                        return fed(n.id, port) || n.literals.count(port) != 0 || n.literals.count(port + ".fparam") != 0;
                    });
                    if (fed(n.id, "value") ? !stored_call_output(g, c, n) : !every_component) {
                        out.push_back({n.id, "SCR.GRAPH.NO_VALUE", label + " sets a vector function output; give each component a value."});
                    }
                } else if (!fed(n.id, "value") && !n.literals.count("value.fparam") &&
                           !(scalar_function_output(n.type) != nullptr && n.literals.count("value"))) {
                    out.push_back({n.id, "SCR.GRAPH.NO_VALUE", label + (scalar_function_output(n.type) != nullptr
                                                                             ? " sets a function output; wire the value it sets into 'value'."
                                                                             : " sets a text output; wire the text it sets into 'value'.")});
                }
                break;
            case NodeRole::GetVariable:
            case NodeRole::SetVariable: {
                const GraphVariable* v = find_variable(g, n.variable);
                const auto parts = v != nullptr && e->role == NodeRole::SetVariable ? variable_parts(v->kind) : std::vector<std::string_view>{};
                const auto components_set = std::count_if(parts.begin(), parts.end(), [&](std::string_view part) {
                    const std::string port = "value." + std::string(part);
                    return fed(n.id, port) || n.literals.count(port) != 0 || n.literals.count(port + ".fparam") != 0;
                });
                if (v == nullptr) {
                    out.push_back({n.id, "SCR.GRAPH.NO_VARIABLE", label + " has no variable; pick one on the node."});
                } else if (v->kind == VarKind::AssetElement) {
                    if (components_set != static_cast<std::ptrdiff_t>(parts.size()))
                        out.push_back({n.id, "SCR.GRAPH.NO_VALUE", label + " remembers a part of a file. Fill in all four: kind of file, which file, which part and kind of part."});
                } else if (components_set != 0 && (components_set != static_cast<std::ptrdiff_t>(parts.size()) || fed(n.id, "value"))) {
                    out.push_back({n.id, "SCR.GRAPH.NO_VALUE",
                                   label + " sets part of a " + std::string(var_kind_word(v->kind)) +
                                       " variable; set every component, or wire the whole vector into 'value'."});
                } else if (e->role == NodeRole::SetVariable && (v->kind == VarKind::String || v->kind == VarKind::Actor || v->kind == VarKind::Real3) &&
                           components_set == 0 && !fed(n.id, "value") && !n.literals.count("value.fparam") &&
                           !(v->kind == VarKind::String && n.literals.count("value")) && !set_actor_literal(n, *v)) {
                    out.push_back({n.id, "SCR.GRAPH.NO_VALUE",
                                   label + " stores a " + std::string(var_kind_word(v->kind)) +
                                       " variable; wire the value it stores into 'value'."});
                }
                break;
            }
            default: break;
        }
    }
    for (const VariableRead& r : g.reads) {
        const GraphVariable* v = find_variable(g, r.variable);
        if (v == nullptr) {
            out.push_back({r.node, "SCR.GRAPH.UNKNOWN_VARIABLE",
                           node_label(g, c, r.node) + " reads '" + r.variable + "', which the graph does not declare."});
            continue;
        }
        if (r.component.empty()) continue;
        const std::optional<CatalogPort> into = find_port(g, c, r.node, r.port, false);
        if (!is_variable_part(v->kind, r.component) || !into || into->type != variable_part_type(v->kind)) {
            out.push_back({r.node, "SCR.GRAPH.VARIABLE_COMPONENT",
                           node_label(g, c, r.node) + " -> '" + r.port + "' reads '" + r.variable + "." + r.component +
                               "'. Only one number of a position, size or colour fits a number input, and only one of the four "
                               "values of a part of a file fits a name input."});
        }
    }
    for (const DataLink& l : g.data) {
        const GraphNode* wire_from = g.node(l.from);
        const GraphNode* wire_to = g.node(l.to);
        if ((wire_from && wire_from->raw) || (wire_to && wire_to->raw)) {
            out.push_back({l.to, "SCR.GRAPH.RAW_WIRE", "A wire touches a stock block, which keeps the inputs it came with; "
                                                       "delete the wire."});
            continue;
        }
        if (HelperPortProblem why = helper_port_problem(g, c, l); !why.text.empty()) {
            out.push_back({l.to, std::string(why.code), std::move(why.text)});
            continue;
        }
        if (const std::string why = wire_problem(g, c, l); !why.empty()) {
            out.push_back({l.to, "SCR.GRAPH.WIRE", why});
            continue;
        }
        if (wire_from != nullptr && wire_from->type == kCallFunctionType && (wire_to == nullptr || !stored_call_output(g, c, *wire_to))) {
            out.push_back({l.to, "SCR.GRAPH.CALL_OUTPUT", node_label(g, c, l.from) + " '" + l.out_port +
                                                              "' is stored only by a Set Variable or Set Function Output of its kind that the call leads to; "
                                                              "link the call's exit to that node and wire nothing else from it."});
        }
    }
    std::set<u32> read_outputs;
    for (const DataLink& l : g.data) read_outputs.insert(l.from);
    for (const GraphNode& n : g.nodes) {
        const NodeTypeInfo* e = c.find(n.type);
        if (e == nullptr || !e->is_expression) continue;
        // The engine evaluates an expression only for the accessor that reads its output, so an expression nothing
        // reads is never asked for an input (stock ships such orphans with their inputs unset).
        const bool evaluated = read_outputs.contains(n.id) || lift_kind_off("graph_orphan_expression");
        for (const CatalogPort& p : e->ports) {
            if (p.output || !evaluated || fed(n.id, p.name) || n.literals.contains(p.name) || n.literals.contains(p.name + ".fparam")) continue;
            if (e->helper_key != 0 && std::ranges::any_of(g.data, [&](const DataLink& l) { return l.from == n.id && l.out_port == p.name; })) continue;
            if (vector_input_of(*e, p.name) != nullptr) continue;   // answered for by its whole-vector input
            const auto component_set = [&](char axis) {
                const std::string component = p.name + '.' + axis;
                return fed(n.id, component) || n.literals.contains(component) || n.literals.contains(component + ".fparam");
            };
            if (p.type == PinType::Vector &&
                (detail::g_mutant_stock_unset_zeroed || std::ranges::all_of(vector_port_axes(*e, p.name, false), component_set))) {
                continue;
            }
            if (p.type == PinType::Real2 && component_set('x') && component_set('y')) continue;
            out.push_back({n.id, "SCR.GRAPH.EXPR_INPUT_UNSET",
                           node_label(g, c, n.id) + " needs a value for '" + p.name + "'. The game asks for every input of this step: "
                           "set it on the step, or link something to it."});
        }
        const bool cyclic = std::any_of(g.data.begin(), g.data.end(),
                                        [&](const DataLink& l) { return l.to == n.id && feeds(g, n.id, l.from); });
        if (cyclic) {
            out.push_back({n.id, "SCR.GRAPH.EXPR_CYCLE",
                           node_label(g, c, n.id) + " depends on its own output through its input wires; break the loop."});
        }
    }
    if (const std::optional<u32> looped = zero_latency_cycle(g, c)) {
        out.push_back({*looped, "SCR.GRAPH.EXEC_LOOP_NO_WAIT",
                       node_label(g, c, *looped) + " runs again in the same frame through a loop with no Delay or Wait A "
                       "Frame in it, which would hang the game. Put a Delay in the loop."});
    }
    if (!g.nodes.empty() && !has_entry) {
        out.push_back({0, "SCR.GRAPH.NO_ENTRY",
                       "The graph has no 'On Start' or 'On Event' node, so nothing in it would ever run."});
    }
    // A stock script that shipped with no nodes is rebuilt as the same empty module.
    const bool shipped_empty = g.entry_order && g.entry_order->empty() && g.raw_functions.empty() && g.functions.empty();
    if (g.nodes.empty() && !shipped_empty) out.push_back({0, "SCR.GRAPH.EMPTY", "The graph is empty."});
    return out;
}

namespace {

// The type letter of an `fparam` leaf an input of this type reads; a text parameter is held inline.
char param_type_char(PinType t) {
    return t == PinType::Real ? 'f' : t == PinType::Int ? 'i' : t == PinType::Bool ? 'b'
         : t == PinType::Text || t == PinType::FixedText ? 's' : 'q';
}

// an engine node's own input: an actor one copies the calling function's whole actor parameter
static char input_param_char(PinType t) { return t == PinType::Actor ? 'a' : param_type_char(t); }

// The module member a graph variable lowers to: codegen keys script_get/set_variable by the hex name
// hash a variable's name ends in. The stock symbol hash is unknown (G4), so an authored variable is
// keyed by its rad_hash, which only this module ever asks for.
std::string variable_member(const GraphVariable& v) {
    return v.name + "_" + hex(v.hash != 0 ? v.hash : static_cast<u64>(rad_hash(v.name)));
}

// codegen measures Flag; the editor's true/false variable is the same one-byte member.
VarKind lowered_kind(VarKind k) { return k == VarKind::Bool ? VarKind::Flag : k; }

u32 kind_size(VarKind k) {
    switch (lowered_kind(k)) {
        case VarKind::Flag:   return 1;
        case VarKind::Symbol: return 8;
        default:              return 4;
    }
}

// One operator root: the operator nodes behind a value, written as the `op:` body codegen_expr.cpp
// parses. Each node is written once however many inputs it feeds.
class DagWriter {
public:
    DagWriter(const AuthoredGraph& g, const NodeCatalog& c) : g_(g), c_(c) {}

    std::optional<std::string> body(u32 op, std::string_view out_port) {
        const NodeTypeInfo& e = *c_.find(g_.node(op)->type);
        const auto value = node(op, out_port);
        if (!value) return std::nullopt;
        char type = e.result;
        if (!e.results.empty()) {
            const auto port = std::find_if(e.ports.begin(), e.ports.end(), [&](const CatalogPort& p) { return p.output && p.name == result_port(e, out_port); });
            type = port->type == PinType::Real ? 'f' : port->type == PinType::Int ? 'i' : port->type == PinType::Bool ? 'b'
                 : port->type == PinType::Symbol ? 'q' : port->type == PinType::Actor ? 'a' : 's';
        }
        if (*value + 1 != steps_.size()) steps_.push_back(steps_[*value]);   // the body's last step is its result; steps are pure
        std::string out = std::string("op:") + type;
        for (const std::string& s : steps_) out += ";" + s;
        return out;
    }
    // the body that evaluates one input of a node: its wire, its variable, its parameter or its set value
    std::optional<std::string> input_body(u32 id, const CatalogPort& in) {
        if (!input(id, in)) return std::nullopt;
        std::string out = std::string("op:") + input_param_char(in.type);
        for (const std::string& s : steps_) out += ";" + s;
        return out;
    }
    const std::string& error() const noexcept { return error_; }

private:
    std::size_t push(std::string step) {
        steps_.push_back(std::move(step));
        return steps_.size() - 1;
    }
    std::string ref(std::size_t k) const { return "#" + std::to_string(k); }

    std::size_t literal(PinType t, u64 bits) {
        char buf[24];
        if (t == PinType::Symbol) {
            std::snprintf(buf, sizeof buf, "q %016llx", static_cast<unsigned long long>(bits));
            return push(buf);
        }
        if (t != PinType::Bool) {
            std::snprintf(buf, sizeof buf, "%c %08x", t == PinType::Real ? 'f' : 'i', static_cast<unsigned>(bits));
            return push(buf);
        }
        // the grammar has no flag leaf: a true/false literal is an integer compare
        const std::size_t value = push(bits != 0 ? "i 00000001" : "i 00000000");
        const std::size_t zero = push("i 00000000");
        return push("ine " + ref(value) + " " + ref(zero));
    }

    std::size_t text(const std::string& value) {
        static constexpr char kDigits[] = "0123456789abcdef";
        std::string step = "s ";
        for (const char ch : value) {
            step += kDigits[static_cast<u8>(ch) >> 4];
            step += kDigits[static_cast<u8>(ch) & 15];
        }
        return push(std::move(step));
    }

    std::size_t variable(const VariableRead& r) {
        const std::string member = variable_member(*find_variable(g_, r.variable));
        return push("var " + (r.component.empty() ? member : member + "." + r.component));
    }

    std::optional<std::size_t> input(u32 id, const CatalogPort& in) {
        for (const DataLink& l : g_.data) {
            if (l.to != id || l.in_port != in.name) continue;
            const GraphNode& src = *g_.node(l.from);
            const NodeTypeInfo& type = *c_.find(src.type);
            if (type.role == NodeRole::GetVariable) return variable(VariableRead{src.variable});
            if (type.is_expression) {
                char leaf[48];
                std::snprintf(leaf, sizeof leaf, "port node_%x ", src.id);
                return push(leaf + l.out_port);
            }
            return node(l.from, l.out_port);
        }
        for (const VariableRead& r : g_.reads) {
            if (r.node == id && r.port == in.name) return variable(r);
        }
        const GraphNode& n = *g_.node(id);
        if (const auto param = n.literals.find(in.name + ".fparam"); param != n.literals.end()) {
            return push(std::string("fparam ") + input_param_char(in.type) + " " + std::to_string(param->second.bits));
        }
        const auto lit = n.literals.find(in.name);
        if (in.type == PinType::FixedText) return text(lit == n.literals.end() ? std::string{} : lit->second.text);
        return literal(in.type, lit == n.literals.end() ? 0 : lit->second.bits);
    }

    // a helper row's output port; a one-output node also answers to no port
    static std::string_view result_port(const NodeTypeInfo& e, std::string_view out_port) {
        return out_port.empty() && e.results.size() == 1 ? std::string_view(e.results.front().first) : out_port;
    }

    struct Emitted { std::size_t base{}; std::vector<std::size_t> args; std::optional<std::size_t> last; };

    std::optional<std::size_t> pick(u32 id, const NodeTypeInfo& e, const Emitted& d, std::string_view out_port) {
        if (e.results.empty()) return d.last;
        const std::string_view want = result_port(e, out_port);
        for (const auto& [port, ref] : e.results) {
            if (port != want) continue;
            if (detail::g_mutant_inout_no_writeback) {
                std::size_t arg = 0;
                for (const CatalogPort& p : e.ports) {
                    if (p.output) continue;
                    if (p.name == want) return d.args.at(arg);
                    ++arg;
                }
            }
            if (ref.starts_with('#')) return d.base + std::stoul(ref.substr(1));
            return d.args.at(std::stoul(ref));
        }
        error_ = node_label(g_, c_, id) + " has no output '" + std::string(want) + "'.";
        return std::nullopt;
    }

    std::optional<std::size_t> node(u32 id, std::string_view out_port) {
        const NodeTypeInfo& e = *c_.find(g_.node(id)->type);
        if (const auto d = done_.find(id); d != done_.end()) return pick(id, e, d->second, out_port);
        if (e.role != NodeRole::Operator) {
            error_ = node_label(g_, c_, id) + " cannot feed an operator.";
            return std::nullopt;
        }
        if (!active_.insert(id).second) {
            error_ = node_label(g_, c_, id) + " depends on its own result.";
            return std::nullopt;
        }
        std::vector<std::size_t> args;
        for (const CatalogPort& p : e.ports) {
            if (p.output) continue;
            const auto v = input(id, p);
            if (!v) return std::nullopt;
            args.push_back(*v);
        }
        const std::size_t base = steps_.size();
        for (const std::string& step : e.steps) {
            std::istringstream tokens(step);
            std::string op, operand, out;
            tokens >> op;
            if (op == "graph" || op == "thread" || op == "qthread" || op == "f" || op == "i" || op == "q" || op == "s") {   // the template's own leaf
                push(step);
                continue;
            }
            out = op;
            while (tokens >> operand) {
                out += " " + (operand[0] == '#' ? ref(base + std::stoul(operand.substr(1))) : ref(args.at(std::stoul(operand))));
            }
            push(std::move(out));
        }
        active_.erase(id);
        const std::optional<std::size_t> last = e.steps.empty() ? std::nullopt : std::optional<std::size_t>(steps_.size() - 1);
        return pick(id, e, done_[id] = Emitted{base, std::move(args), last}, out_port);
    }

    const AuthoredGraph& g_;
    const NodeCatalog&   c_;
    std::vector<std::string> steps_;
    std::map<u32, Emitted> done_;
    std::set<u32> active_;
    std::string error_;
};

// Value-numbers one `op:` body's steps against a table shared with the body it is compared to.
std::optional<std::vector<std::size_t>> number_dag_steps(std::string_view body, std::map<std::string, std::size_t>& table) {
    if (!body.starts_with("op:")) return std::nullopt;
    body.remove_prefix(3);
    std::vector<std::size_t> numbers;
    bool first = true;
    while (!body.empty() || first) {
        const std::size_t cut = body.find(';');
        const std::string_view step = body.substr(0, cut);
        body = cut == std::string_view::npos ? std::string_view{} : body.substr(cut + 1);
        std::string key;
        if (first) {
            key = "type " + std::string(step);
            first = false;
        } else if (step.starts_with("port node_")) {
            const std::string_view rest = step.substr(10);
            const std::size_t space = rest.find(' ');
            u64 id{};
            const auto [end, ec] = std::from_chars(rest.data(), rest.data() + std::min(space, rest.size()), id, 16);
            if (ec != std::errc{} || space == std::string_view::npos || end != rest.data() + space) return std::nullopt;
            key = "port " + hex(id) + std::string(rest.substr(space));
        } else {
            std::istringstream tokens{std::string(step)};
            std::string token;
            tokens >> key;
            while (tokens >> token) {
                if (token[0] != '#') {
                    key += " " + token;
                    continue;
                }
                std::size_t ref{};
                const auto [end, ec] = std::from_chars(token.data() + 1, token.data() + token.size(), ref);
                if (ec != std::errc{} || end != token.data() + token.size() || ref + 1 >= numbers.size()) return std::nullopt;
                key += " #" + std::to_string(numbers[ref + 1]);
            }
        }
        numbers.push_back(table.emplace(std::move(key), table.size()).first->second);
    }
    if (numbers.size() < 2) return std::nullopt;
    return numbers;
}

std::optional<u64> port_step_node(std::string_view step) {
    if (!step.starts_with("port node_")) return std::nullopt;
    const std::string_view digits = step.substr(10, step.find(' ', 10) - 10);
    u64 id{};
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), id, 16);
    if (ec != std::errc{} || end != digits.data() + digits.size()) return std::nullopt;
    return id;
}

// An edited operator tree keeps the order stock evaluates the engine nodes it still reads in: a port step whose
// node stock evaluates before a node pulled earlier in the tree moves ahead of it. A port step has no operands
// and the other steps only compute, so the engine evaluations are all that change places.
std::string in_stock_pull_order(const std::string& body, std::string_view stock) {
    std::map<u64, std::size_t> stock_rank;
    for (std::size_t at = 0; at < stock.size();) {
        const std::size_t cut = std::min(stock.find(';', at), stock.size());
        if (const auto node = port_step_node(stock.substr(at, cut - at))) stock_rank.try_emplace(*node, stock_rank.size());
        at = cut + 1;
    }
    std::vector<std::string> steps;   // steps[0] is the `op:<type>` header, steps[k] the value #k-1
    for (std::size_t at = 0;;) {
        const std::size_t cut = body.find(';', at);
        steps.push_back(body.substr(at, cut - at));
        if (cut == std::string::npos) break;
        at = cut + 1;
    }
    const std::size_t count = steps.size() - 1;
    std::vector<std::optional<std::size_t>> rank(count);
    std::vector<std::size_t> ranked;
    for (std::size_t k = 0; k < count; ++k) {
        const auto node = port_step_node(steps[k + 1]);
        const auto r = node ? stock_rank.find(*node) : stock_rank.end();
        if (r == stock_rank.end()) continue;
        rank[k] = r->second;
        ranked.push_back(k);
    }
    std::stable_sort(ranked.begin(), ranked.end(), [&](std::size_t a, std::size_t b) { return *rank[a] < *rank[b]; });
    // At each ranked port, every ranked port stock evaluates no later goes first, so the ranked ports placed are
    // always a prefix of `ranked`.
    std::vector<std::size_t> order;
    std::vector<bool> placed(count, false);
    std::size_t next_ranked = 0;
    for (std::size_t k = 0; k < count; ++k) {
        if (placed[k]) continue;
        if (rank[k]) {
            while (next_ranked < ranked.size() && *rank[ranked[next_ranked]] <= *rank[k]) {
                placed[ranked[next_ranked]] = true;
                order.push_back(ranked[next_ranked++]);
            }
            continue;
        }
        placed[k] = true;
        order.push_back(k);
    }
    if (std::is_sorted(order.begin(), order.end())) return body;
    std::vector<std::size_t> moved_to(count);
    for (std::size_t at = 0; at < count; ++at) moved_to[order[at]] = at;
    std::string out = steps[0];
    for (const std::size_t k : order) {
        std::istringstream tokens(steps[k + 1]);
        std::string token, step;
        while (tokens >> token) {
            if (!step.empty()) step += ' ';
            step += token[0] == '#' ? "#" + std::to_string(moved_to[std::stoul(token.substr(1))]) : token;
        }
        out += ";" + step;
    }
    return out;
}

}  // namespace

std::string lowered_variable_member(const GraphVariable& v) { return variable_member(v); }

std::optional<std::string> operator_root_body(const AuthoredGraph& g, const NodeCatalog& c, u32 op, std::string& error, std::string_view out_port) {
    DagWriter dag(g, c);
    std::optional<std::string> body = dag.body(op, out_port);
    if (!body) error = dag.error();
    return body;
}

bool same_operator_dag(std::string_view a, std::string_view b) {
    std::map<std::string, std::size_t> table;
    const auto left = number_dag_steps(a, table);
    const auto right = number_dag_steps(b, table);
    return left && right && left->front() == right->front() && left->back() == right->back();
}

namespace detail {
bool g_mutant_lower_one_fold = false;   // must-fail lever: lower() keeps the first On Event folded onto a node
bool g_mutant_edited_tree_order = false;   // must-fail lever: an edited operator tree lowers in its nodes' order, not stock's pulls
}

namespace {

enum class Spawns { Nothing, Body, Call, Exits, Plays };

Spawns spawns_of(const GraphNode& n) {
    if (n.raw) return Spawns::Nothing;
    if (n.type == kWhileType || n.type == kRepeatType || n.type == kForLoopType) return Spawns::Body;
    if (n.type == kCallFunctionType) return Spawns::Call;
    if (n.type == kForkType) return Spawns::Exits;
    return n.type == kPlayTimelineType ? Spawns::Plays : Spawns::Nothing;
}

bool is_added(const AuthoredGraph& g, u32 node) { return g.stock_last_id != 0 && node > g.stock_last_id; }

// How many threads a script needs. A loop's body, a called function, a fork's further exits and a timeline's plays
// each run on a thread of their own; with none free the node waits for one, and a loop holding the last thread waits
// for ever.
class ThreadNeed {
public:
    explicit ThreadNeed(const AuthoredGraph& g, bool count_added = true) : g_(g), count_added_(count_added) {
        for (const ExecLink& l : g.links) links_[l.from].push_back(&l);
        for (const PlayLink& p : g.plays) plays_[p.from].push_back(p.to);
    }

    u32 whole_script() {
        u64 starts = 0, threads = 0;
        const auto start = [&](u64 times, u32 node) {
            starts += times;
            threads += times * from(node);
        };
        for (const GraphNode& n : g_.nodes) {
            if (!counts(n.id)) continue;
            const std::string_view type = n.raw ? std::string_view(n.raw->node.type_class) : std::string_view(n.type);
            if (type == kOnStartType || type == kOnRunType || type == kOnInitializeType || type == kOnCheckpointType ||
                type == "FLOW_AUTORUN" || type == "FLOW_ONEVENT") {
                start(1, n.id);
            } else if (type == kOnEventType) {
                for (std::size_t k = 0; k < event_count(n); ++k) start(listener_limit(n, k), n.id);
            }
        }
        for (const GraphFunction& f : g_.functions) {
            if (f.concurrency != 0 && counts(f.entry)) start(f.concurrency, f.entry);
        }
        constexpr u64 kMostSpawned = 256;
        return static_cast<u32>(starts + std::min(threads - starts, kMostSpawned));
    }

private:
    bool counts(u32 node) const { return count_added_ || !is_added(g_, node); }

    // The most threads one thread reaching `node` has at once, itself included. Forks double along a chain, hence the limit.
    u64 from(u32 node) {
        if (const auto known = most_.find(node); known != most_.end()) return known->second;
        most_[node] = 1;   // a wire back to a node on the way there adds nothing
        const GraphNode* n = g_.node(node);
        if (n == nullptr) return 1;
        const Spawns spawns = counts(node) ? spawns_of(*n) : Spawns::Nothing;
        u64 body = 1, after = 1, together = 0;
        if (const auto out = links_.find(node); out != links_.end()) {
            for (const ExecLink* l : out->second) {
                const u64 there = from(l->to);
                together += there;
                u64& most = spawns == Spawns::Body && l->exit == 0 ? body : after;
                most = std::max(most, there);
            }
        }
        u64 own = 1;
        if (spawns == Spawns::Body) {
            own = 1 + body;
        } else if (spawns == Spawns::Exits) {
            own = together;
        } else if (spawns == Spawns::Call) {
            const GraphFunction* f = find_function(g_, n->variable);
            own = 1 + (f != nullptr ? from(f->entry) : 1);
        } else if (spawns == Spawns::Plays) {
            for (const u32 to : plays_[node]) own += from(to);
        }
        constexpr u64 kMostPerStart = 256;
        return most_[node] = std::min(std::max(own, after), kMostPerStart);
    }

    const AuthoredGraph& g_;
    const bool count_added_;
    std::map<u32, std::vector<const ExecLink*>> links_;
    std::map<u32, std::vector<u32>> plays_;
    std::map<u32, u64> most_;
};

}  // namespace

u32 thread_count(const AuthoredGraph& g) {
    if (g.thread_count != 0) {
        const u32 asked = ThreadNeed(g).whole_script(), asked_by_stock = ThreadNeed(g, false).whole_script();
        const bool added = std::ranges::any_of(g.nodes, [&](const GraphNode& n) { return is_added(g, n.id) && spawns_of(n) != Spawns::Nothing; });
        if (added || asked > asked_by_stock) return std::max(g.thread_count + (asked - asked_by_stock), asked);
    }
    // Stock's pool is not the sum of its listeners' limits (a6020042: 6 threads for more listeners), so
    // its count stands unless an entry node alone asks for more: an On Event for its largest limit.
    u32 entries = 0;
    for (const GraphNode& n : g.nodes) {
        if (n.type == kOnEventType) {
            u64 most = 1;
            for (std::size_t k = 0; k < event_count(n); ++k) most = std::max(most, listener_limit(n, k));
            entries += static_cast<u32>(most);
        } else if (n.type == kOnStartType || n.type == kOnRunType ||
                   (n.raw && (n.raw->node.type_class == "FLOW_AUTORUN" || n.raw->node.type_class == "FLOW_ONEVENT"))) {
            ++entries;
        }
    }
    if (g.thread_count != 0 && g.thread_count >= entries) return g.thread_count;
    return std::max(ThreadNeed(g).whole_script(), 1u);
}

std::vector<std::string> input_order(const AuthoredGraph& g, const NodeCatalog& c, u32 node) {
    std::vector<std::string> inputs;
    for (CatalogPort& p : node_ports(g, c, node)) {
        if (!p.output) inputs.push_back(std::move(p.name));
    }
    if (const auto recorded = std::ranges::find(g.accessor_orders, node, &GraphAccessorOrder::node); recorded != g.accessor_orders.end()) {
        std::ranges::stable_sort(inputs, {}, [&](const std::string& port) { return std::ranges::find(recorded->ports, port_member(port)) - recorded->ports.begin(); });
    }
    return inputs;
}

Result<ScriptGraph> lower(const AuthoredGraph& g, const NodeCatalog& c, const model::Document& doc, std::string_view asset) {
    if (const auto game = without_server_inputs(g, c)) return lower(*game, c, doc, asset);
    if (const auto game = with_instance_switches(g, doc, asset)) return lower(*game, c, doc, asset);
    std::vector<Diagnostic> refused;
    for (const GraphRefusal& r : unsupported_constructs(g, c, doc)) {
        refused.push_back(blocking(r.code, r.message, std::string(asset)));
    }
    if (!refused.empty()) return refused;

    ScriptGraph out;
    out.asset = std::string(asset);
    out.event_names = literal_event_names(g);
    std::vector<const GraphNode*> ordered;
    for (const GraphNode& n : g.nodes) ordered.push_back(&n);
    std::sort(ordered.begin(), ordered.end(), [](const GraphNode* a, const GraphNode* b) { return a->id < b->id; });
    std::map<u32, NodeId> aliased_ids;   // editor alias -> the lifted id lower() writes
    std::set<u64> kept;
    for (const GraphNode& n : g.nodes) {
        if (n.raw || n.lifted_id) aliased_ids.emplace(n.id, lowered_id(n));
        kept.insert(lowered_id(n).raw);
    }
    const auto full_id = [&](u32 id) {
        const auto it = aliased_ids.find(id);
        return it == aliased_ids.end() ? NodeId{id} : it->second;
    };

    const auto read_body = [&](const VariableRead& r) {
        const GraphVariable& v = *find_variable(g, r.variable);
        const std::string member = variable_member(v);
        const bool id = v.kind == VarKind::AssetElement || v.kind == VarKind::Symbol;
        return std::string(id ? "op:q;var " : "op:f;var ") + (r.component.empty() ? member : member + "." + r.component);
    };
    const auto referent = [&](const std::string& name) {
        const GraphVariable& v = *find_variable(g, name);
        return ReferentRef{ReferentClass::Variable, variable_member(v), lowered_kind(v.kind)};
    };
    // What feeds an input: a wire's source node, a variable read, or neither (the literal or zero).
    // nodeid: the read is `<port>.nodeid`, an actor input rebuilt from the variable's node id alone
    struct Feed { const GraphNode* node{}; const NodeTypeInfo* type{}; const VariableRead* read{}; const DataLink* link{}; bool nodeid{}; };
    const auto feed = [&](u32 id, std::string_view port) {
        Feed f;
        for (const DataLink& l : g.data) {
            if (l.to == id && l.in_port == port) {
                f.node = g.node(l.from);
                f.type = c.find(f.node->type);
                f.link = &l;
            }
        }
        for (const VariableRead& r : g.reads) {
            if (r.node != id) continue;
            if (r.port == port) {
                f.read = &r;
                f.nodeid = false;
            } else if (f.read == nullptr && r.port.size() == port.size() + 7 && r.port.starts_with(port) && r.port.ends_with(".nodeid")) {
                f.read = &r;
                f.nodeid = true;
            }
        }
        return f;
    };
    // An input fed by an operator becomes an operator root; one fed by an engine expression, a data
    // edge codegen evaluates through the expression's accessor; one fed by a variable, a variable edge.
    const auto wire_input = [&](u32 id, const std::string& port) -> bool {
        const Feed f = feed(id, port);
        if (const auto& set = g.node(id)->literals; set.contains(port + ".accessor")) {   // a plain copy, by its own accessor
            const std::string* variable = f.node != nullptr && f.type->role == NodeRole::GetVariable ? &f.node->variable
                                          : f.node == nullptr && f.read != nullptr                   ? &f.read->variable : nullptr;
            const auto into = find_port(g, c, id, port, false);
            const auto param = set.find(port + ".fparam");
            const bool copies_param = f.node == nullptr && f.read == nullptr && param != set.end();
            if (into && (variable != nullptr || copies_param)) {
                const char type = input_param_char(into->type);
                out.expression_roots.push_back({PortRef{full_id(id), port}, std::string("op:") + type + ';' +
                                                    (variable != nullptr ? "var " + variable_member(*find_variable(g, *variable))
                                                                         : std::string("fparam ") + type + ' ' + std::to_string(param->second.bits))});
                return true;
            }
        }
        const bool component = port.size() > 2 && port[port.size() - 2] == '.' && std::string_view("xyzw").find(port.back()) != std::string_view::npos;
        // a vector input's components share one accessor in stock, which codegen builds only from operator roots
        const NodeTypeInfo* dst = c.find(g.node(id)->type);
        if (f.node != nullptr && f.type->is_expression) {
            // an engine expression's vector input takes the vector whole, as one data edge
            const auto into = dst != nullptr && dst->is_expression ? find_port(g, c, id, port, false) : std::nullopt;
            const bool whole_input = into && into->type == PinType::Vector;
            if (const auto from = find_port(g, c, f.node->id, f.link->out_port, true); from && from->type == PinType::Vector && !whole_input) {
                for (const char axis : detail::g_mutant_wire_three_lanes ? std::string_view("xyz") : vector_port_axes(*f.type, f.link->out_port, true)) {
                    char leaf[48];
                    std::snprintf(leaf, sizeof leaf, "op:f;port node_%x ", f.node->id);
                    out.expression_roots.push_back({PortRef{full_id(id), port + "." + axis}, leaf + f.link->out_port + "." + axis});
                }
                return true;
            }
        }
        if (f.node != nullptr && f.type->is_expression && component && dst != nullptr && !dst->is_expression) {
            char leaf[48];
            std::snprintf(leaf, sizeof leaf, "op:f;port node_%x ", f.node->id);
            out.expression_roots.push_back({PortRef{full_id(id), port}, leaf + f.link->out_port});
            return true;
        }
        if (f.node != nullptr && f.type->is_expression) {
            out.data_edges.push_back({PortRef{full_id(f.node->id), f.link->out_port}, PortRef{full_id(id), port}});
            return true;
        }
        if (f.node != nullptr && f.type->role == NodeRole::Operator) {
            DagWriter dag(g, c);
            const auto body = dag.body(f.node->id, f.link->out_port);
            if (!body) {
                refused.push_back(blocking("SCR.GRAPH.WIRE", dag.error(), std::string(asset)));
                return false;
            }
            const auto stock = std::find_if(g.operator_orders.begin(), g.operator_orders.end(),
                                            [&](const GraphOperatorOrder& o) { return o.node == id && o.port == port; });
            std::string written = *body;
            if (stock != g.operator_orders.end()) {
                if (same_operator_dag(stock->body, *body)) written = stock->body;
                else if (!detail::g_mutant_edited_tree_order) written = in_stock_pull_order(*body, stock->body);
            }
            out.expression_roots.push_back({PortRef{full_id(id), port}, std::move(written)});
            return true;
        }
        if (f.node == nullptr && f.read != nullptr && !f.read->component.empty()) {   // no edge form: a one-leaf root
            out.expression_roots.push_back({PortRef{full_id(id), port}, read_body(*f.read)});
            return true;
        }
        const std::string* variable = f.node != nullptr ? &f.node->variable : f.read != nullptr ? &f.read->variable : nullptr;
        if (variable != nullptr)
            out.variable_port_edges.push_back({referent(*variable), PortRef{full_id(id), f.nodeid ? std::string(port) + ".nodeid" : std::string(port)}});
        return variable != nullptr;
    };

    // The variable a Repeat or For Loop counts to; null when its count comes from elsewhere.
    const auto count_variable = [](const Feed& f) -> const std::string* {
        if (f.node != nullptr) return f.type->role == NodeRole::GetVariable ? &f.node->variable : nullptr;
        return f.read != nullptr ? &f.read->variable : nullptr;
    };

    // A vector Set Variable's component is its own float root, as stock lifts each of value.x, value.y, ...
    const auto lower_component = [&](u32 id, const std::string& port) -> bool {
        const Feed f = feed(id, port);
        const GraphVariable* from = f.read != nullptr                                                   ? find_variable(g, f.read->variable)
                                    : f.node != nullptr && f.type->role == NodeRole::GetVariable ? find_variable(g, f.node->variable)
                                                                                                    : nullptr;
        if (from != nullptr) {
            out.expression_roots.push_back({PortRef{full_id(id), port}, read_body(f.read != nullptr ? *f.read : VariableRead{from->name, id, port})});
            return true;
        }
        if (f.node != nullptr) return wire_input(id, port);
        const GraphNode& n = *g.node(id);
        const GraphVariable* into = n.type == kSetVariableType ? find_variable(g, n.variable) : nullptr;
        const bool symbol = into != nullptr && variable_part_type(into->kind) == PinType::Symbol;
        if (const auto param = n.literals.find(port + ".fparam"); param != n.literals.end()) {
            out.expression_roots.push_back({PortRef{full_id(id), port}, (symbol ? "op:q;fparam q " : "op:f;fparam f ") + std::to_string(param->second.bits)});
            return true;
        }
        const auto lit = n.literals.find(port);
        const u64 bits = lit == n.literals.end() ? 0 : lit->second.bits;
        char body[32];
        if (symbol) std::snprintf(body, sizeof body, "op:q;q %016llx", static_cast<unsigned long long>(bits));
        else std::snprintf(body, sizeof body, "op:f;f %08x", static_cast<unsigned>(bits & 0xFFFFFFFFull));
        out.expression_roots.push_back({PortRef{full_id(id), port}, body});
        return true;
    };

    out.literal_pool = g.literal_pool;
    u64 next_pool_key = g.literal_pool.empty() ? 1 : g.literal_pool.rbegin()->first + 1;
    // A literal as the engine reads it; nullopt for absent text, which is the zeroed member.
    const auto literal_value = [&](const Literal& lit) -> std::optional<ConstValue> {
        ConstValue v{false, lit.bits};
        switch (lit.type) {
            case PinType::Int: v.bits = static_cast<u64>(static_cast<i64>(static_cast<i32>(lit.bits))); break;
            case PinType::Real: v.bits = lit.bits & 0xFFFFFFFFull; break;
            case PinType::Bool: v.bits = lit.bits & 0xFF; break;   // a flag keeps the byte the script holds
            case PinType::Actor: v.bits = lowered_actor(doc, lit).value_or(0); break;
            case PinType::Text:
            case PinType::FixedText:
                if (lit.text.empty() && !lit.empty_text) return std::nullopt;
                v = ConstValue{true, next_pool_key++};
                out.literal_pool.emplace(v.bits, std::vector<u8>(lit.text.begin(), lit.text.end()));
                break;
            default: break;
        }
        return v;
    };
    // An engine expression: no body, evaluated by the accessor of whatever reads its output. Its
    // inputs are filled from the same three sources a Bind port takes (unsupported_constructs has
    // refused an unset one).
    const auto lower_expression = [&](const GraphNode& n, const NodeTypeInfo& e) {
        NodeInstance inst;
        inst.id = full_id(n.id);
        inst.type_class = e.bind_class;
        inst.type_hash = e.typehash;
        inst.has_execute_body = false;
        const auto component_fed = [&](const CatalogPort& whole) {
            return std::ranges::any_of(vector_port_axes(e, whole.name, false), [&](char axis) {
                const std::string part = whole.name + '.' + axis;
                const Feed f = feed(n.id, part);
                return f.node != nullptr || f.read != nullptr || n.literals.contains(part + ".fparam");
            });
        };
        for (const CatalogPort& p : e.ports) {
            if (p.output) continue;
            if (const CatalogPort* whole = vector_input_of(e, p.name)) {
                // a component a wire or variable feeds is its own float root, as stock lifts it
                if (component_fed(*whole)) lower_component(n.id, p.name);
                continue;
            }
            if (const Feed whole = feed(n.id, p.name);
                p.type == PinType::Vector && !component_fed(p) && whole.node == nullptr && whole.read == nullptr) {
                // a constant vector is one constant-table cell, copied whole
                const std::string_view axes = vector_port_axes(e, p.name, false);
                std::vector<u8> lanes(4 * axes.size());
                bool set = detail::g_mutant_stock_unset_zeroed;
                for (std::size_t lane = 0; lane < axes.size(); ++lane) {
                    const auto lit = n.literals.find(p.name + '.' + axes[lane]);
                    if (lit == n.literals.end()) continue;
                    set = true;
                    for (unsigned i = 0; i < 4; ++i) lanes[4 * lane + i] = static_cast<u8>(lit->second.bits >> (8 * i));
                }
                if (set) {
                    const u64 key = next_pool_key++;
                    out.literal_pool.emplace(key, std::move(lanes));
                    out.literal_bindings.push_back({PortRef{inst.id, p.name}, ConstValue{true, key}});
                }
                continue;
            }
            if (p.type == PinType::Real2 && component_fed(p)) {
                for (const char axis : std::string_view("xy")) lower_component(n.id, p.name + '.' + axis);
                continue;
            }
            const std::size_t variable_edges = out.variable_port_edges.size();
            if (wire_input(n.id, p.name)) {
                // a text port keeps its literal beside a variable wire: the game's compiler passes the literal
                const auto lit = n.literals.find(p.name);
                if (p.type == PinType::Text && out.variable_port_edges.size() > variable_edges && lit != n.literals.end()) {
                    if (const auto v = literal_value(lit->second)) out.literal_bindings.push_back({PortRef{inst.id, p.name}, *v});
                }
                continue;
            }
            if (const auto from = n.literals.find(p.name + ".fparam"); from != n.literals.end()) {
                const std::string t(1, input_param_char(p.type));
                out.expression_roots.push_back({PortRef{inst.id, p.name}, "op:" + t + ";fparam " + t + " " + std::to_string(from->second.bits)});
                continue;
            }
            const auto lit = n.literals.find(p.name);
            if (lit == n.literals.end()) continue;   // an expression nothing reads may leave inputs unset
            if (const auto v = literal_value(lit->second)) out.literal_bindings.push_back({PortRef{inst.id, p.name}, *v});
        }
        out.nodes.push_back(std::move(inst));
    };
    std::set<u32> played;
    for (const PlayLink& p : g.plays) played.insert(p.to);
    std::vector<NodeInstance> terminals;
    // Stock routes every unconnected exit into a body-less node in slot 1 that ends the thread.
    const auto add_stub = [&](NodeId stub) {
        if (std::any_of(terminals.begin(), terminals.end(), [&](const NodeInstance& t) { return t.id == stub; })) return;
        NodeInstance t;
        t.id = stub;
        t.type_class = "FLOW_EXIT";
        t.port_values.push_back({"pin", ConstValue{false, 0}});
        terminals.push_back(std::move(t));
    };
    // A Raw record names a variable by its lifted member (`variable_actor_<hash>`); the typed variable
    // it was imported as lowers under variable_member(). Both end in the hash codegen keys by.
    std::map<u64, ReferentRef> declared_by_hash;
    for (const GraphVariable& v : g.variables) {
        declared_by_hash.emplace(v.hash != 0 ? v.hash : static_cast<u64>(rad_hash(v.name)),
                                 ReferentRef{ReferentClass::Variable, variable_member(v), lowered_kind(v.kind)});
    }
    const auto declared_member = [&](std::string_view member) -> const ReferentRef* {
        const std::size_t cut = member.rfind('_');
        if (cut == std::string_view::npos || member.size() - cut - 1 > 16 || cut + 1 == member.size()) return nullptr;
        const std::string suffix(member.substr(cut + 1));
        if (suffix.find_first_not_of("0123456789abcdef") != std::string::npos) return nullptr;
        const auto it = declared_by_hash.find(std::strtoull(suffix.c_str(), nullptr, 16));
        return it != declared_by_hash.end() ? &it->second : nullptr;
    };
    const auto to_declared = [&](ReferentRef& ref) {
        if (ref.cls != ReferentClass::Variable) return;
        if (const ReferentRef* d = declared_member(ref.name)) ref = *d;
    };
    // An operator body (`op:<type>;<part>;...`) names its variable leaves as `var <member>` or `var <member>.<axis>`.
    const auto body_to_declared = [&](std::string& body) {
        if (!body.starts_with("op:")) return;
        std::string out;
        for (std::size_t at = 0;;) {
            const std::size_t end = body.find(';', at);
            const std::string_view part = std::string_view(body).substr(at, end == std::string::npos ? end : end - at);
            const std::string_view leaf = part.starts_with("var ") ? part.substr(4) : std::string_view{};
            const std::string_view axis = leaf.substr(std::min(leaf.find('.'), leaf.size()));
            const ReferentRef* d = leaf.empty() ? nullptr : declared_member(leaf.substr(0, leaf.size() - axis.size()));
            out += d ? "var " + d->name + std::string(axis) : std::string(part);
            if (end == std::string::npos) break;
            out += ';';
            at = end + 1;
        }
        body = std::move(out);
    };
    const auto place_to_declared = [&](auto& self, Place& p) -> void {
        if (p.kind == PlaceKind::Referent) to_declared(p.referent);
        if (p.kind == PlaceKind::Expression) body_to_declared(p.name);
        for (Place& c : p.contributors) self(self, c);
    };
    const auto emit_raw_exit = [&](const ExecutionEdge& t) {
        out.execution_edges.push_back(t);
        if (t.to.slot() == 1 && !kept.count(t.to.raw)) add_stub(t.to);
    };
    // The lift binds no symbol a body leaves at its constructor's ~0 (data_edges' ctor members): lowering
    // writes that ~0, below for a typed node and here for a Raw one (93a27c7b's slot -2 objective nodes).
    std::map<std::string_view, const NodeTypeInfo*> bind_entries;
    const auto bind_unset_symbols = [&](const RawNodeRecord& r) {
        if (bind_entries.empty()) {
            for (const NodeTypeInfo& e : c.entries())
                if (e.role == NodeRole::Bind && !e.is_expression && !e.bind_class.empty()) bind_entries.emplace(e.bind_class, &e);
        }
        const auto e = bind_entries.find(r.node.type_class);
        if (e == bind_entries.end()) return;
        std::set<std::string> bound;
        const auto mark = [&](const PortRef& p) { bound.insert(port_member(p.port)); };
        for (const LiteralBinding& l : r.literals) mark(l.dst);
        for (const VariablePortEdge& v : r.var_reads) mark(v.dst);
        for (const DataEdge& d : r.data_in) mark(d.dst);
        for (const ExpressionRoot& x : r.expr_roots) mark(x.dst);
        for (const DerivedBinding& d : r.derived) mark(d.dst);
        for (const CatalogPort& p : e->second->ports) {
            if (p.output || p.type != PinType::Symbol) continue;
            const std::string member = port_member(p.name);
            if (bound.contains(member) || bound.contains(member + "_fparam")) continue;
            out.literal_bindings.push_back({PortRef{r.node.id, p.name}, ConstValue{false, ~u64{0}}});
        }
    };
    const auto emit_raw = [&](const RawNodeRecord& r) {
        out.nodes.push_back(r.node);
        for (const ExecutionEdge& t : r.exits) emit_raw_exit(t);
        out.literal_bindings.insert(out.literal_bindings.end(), r.literals.begin(), r.literals.end());
        if (!lift_kind_off("raw_bind_null_symbol")) bind_unset_symbols(r);
        for (VariablePortEdge e : r.var_reads) {
            to_declared(e.referent);
            out.variable_port_edges.push_back(std::move(e));
        }
        for (VariableWriteEdge e : r.var_writes) {
            to_declared(e.referent);
            place_to_declared(place_to_declared, e.source);
            out.variable_writes.push_back(std::move(e));
        }
        out.data_edges.insert(out.data_edges.end(), r.data_in.begin(), r.data_in.end());
        for (ExpressionRoot e : r.expr_roots) {
            body_to_declared(e.body);
            out.expression_roots.push_back(std::move(e));
        }
        for (DerivedBinding d : r.derived) {
            for (Place& p : d.contributors) place_to_declared(place_to_declared, p);
            out.derived_bindings.push_back(std::move(d));
        }
        if (r.accessor_order) out.accessor_orders.push_back(*r.accessor_order);
    };
    // On Event's actor for listener k: a variable becomes its actor variable, a level actor its constant.
    // Event k of On Event `n` lowers to listener `slot` of `inst`.
    // An actor filter on `actor_port`: an actor variable's read lowers to `var_port`, a picked actor to `const_port`.
    const auto lower_actor_filter = [&](const GraphNode& n, NodeInstance& inst, const std::string& actor_port, const std::string& var_port,
                                        const std::string& const_port) {
        const Feed f = feed(n.id, actor_port);
        if (f.node != nullptr && f.type->role != NodeRole::GetVariable) {
            refused.push_back(blocking("SCR.GRAPH.WIRE", node_label(g, c, n.id) + " listens to an actor from '" +
                                                             f.type->friendly + "'; wire an actor variable into it.",
                                       std::string(asset)));
            return false;
        }
        const std::string* variable = f.node != nullptr ? &f.node->variable : f.read != nullptr ? &f.read->variable : nullptr;
        if (variable != nullptr) {
            out.variable_port_edges.push_back({referent(*variable), PortRef{inst.id, var_port}});
            return true;
        }
        const auto lit = n.literals.find(actor_port);
        if (lit == n.literals.end()) return true;
        if (lit->second.bits == 0) return true;
        const std::optional<u64> nodeid = lit->second.game_none ? std::nullopt : lowered_actor(doc, lit->second);
        if (!nodeid) {
            refused.push_back(blocking("SCR.GRAPH.MISSING_ACTOR", node_label(g, c, n.id) +
                                           " listens to an actor that is not in the level; pick another.", std::string(asset)));
            return false;
        }
        inst.port_values.push_back({const_port, ConstValue{false, *nodeid}});
        return true;
    };
    const auto lower_listen_filters = [&](const GraphNode& n, NodeInstance& inst, std::size_t k, std::size_t slot) {
        const auto component = n.literals.find(listener_literal("component", k));
        if (component != n.literals.end() && component->second.bits != 0) {
            inst.port_values.push_back({listener_port(slot, "component"), ConstValue{false, component->second.bits}});
        }
        const Feed by = feed(n.id, listener_literal("component", k));
        // a computed component: stock's listener calls the node's `component` accessor on the started thread
        const bool computed = by.node != nullptr && by.read == nullptr && (by.type->role == NodeRole::Operator || by.type->is_expression);
        const bool wired = computed && k == 0 && slot == 0 && inst.id == full_id(n.id) && !lift_kind_off("import_listener_component_expression");
        if (wired) {
            if (!wire_input(n.id, "component")) {
                refused.push_back(blocking("SCR.GRAPH.WIRE", node_label(g, c, n.id) + " listens for a component its listener cannot compute.",
                                           std::string(asset)));
                return false;
            }
            inst.port_values.push_back({listener_port(slot, "component.expression"), ConstValue{false, 1}});
        } else if (by.node != nullptr && by.type->role != NodeRole::GetVariable) {
            refused.push_back(blocking("SCR.GRAPH.WIRE", node_label(g, c, n.id) + " listens for a component from '" +
                                                             by.type->friendly + "'; wire a symbol variable into it.",
                                       std::string(asset)));
            return false;
        }
        const std::string* by_variable = wired ? nullptr : by.node != nullptr ? &by.node->variable : by.read != nullptr ? &by.read->variable : nullptr;
        if (by_variable != nullptr) {
            out.variable_port_edges.push_back({referent(*by_variable), PortRef{inst.id, listener_port(slot, "component")}});
        }
        // a computed actor: the listener calls the node's `actor` accessor on the started thread
        const Feed actor = feed(n.id, listener_actor_port(g, n, k));
        const bool computed_actor = actor.node != nullptr && actor.read == nullptr && (actor.type->role == NodeRole::Operator || actor.type->is_expression);
        if (computed_actor && event_count(n) == 1 && slot == 0 && inst.id == full_id(n.id) && !lift_kind_off("import_listener_actor_expression")) {
            if (!wire_input(n.id, "actor")) {
                refused.push_back(blocking("SCR.GRAPH.WIRE", node_label(g, c, n.id) + " listens to an actor its listener cannot compute.",
                                           std::string(asset)));
                return false;
            }
            inst.port_values.push_back({listener_port(slot, "actor.expression"), ConstValue{false, 1}});
            return true;
        }
        return lower_actor_filter(n, inst, listener_actor_port(g, n, k), listener_port(slot, "actor"), listener_port(slot, "actor_const"));
    };
    // Each event On Event lists is one stock listener starting the thread at the node; the actor filter is shared.
    // `first_slot`: the listeners the node already carries, when several On Events fold onto it.
    const auto lower_listeners = [&](const GraphNode& n, NodeInstance& inst, std::size_t first_slot = 0) {
        for (std::size_t k = 0; k < event_count(n); ++k) {
            const auto ev = n.literals.find(listener_literal("event", k));
            inst.port_values.push_back({listener_port(first_slot + k, "event"), ConstValue{false, ev == n.literals.end() ? 0 : ev->second.bits}});
            inst.port_values.push_back({listener_port(first_slot + k, "limit"), ConstValue{false, listener_limit(n, k)}});
            if (listener_once(n, k)) inst.port_values.push_back({listener_port(first_slot + k, "once"), ConstValue{false, 1}});
            if (!lower_listen_filters(n, inst, k, first_slot + k)) return false;
        }
        return true;
    };
    // Stock frees each started thread whose node's `shouldexecute` accessor answers false; the
    // accessor needs an operator or expression behind it, as Branch's condition does.
    // False after a refusal; `gated` tells whether a gate is wired.
    const auto lower_gate_wire = [&](const GraphNode& n, bool& gated) {
        gated = false;
        const Feed f = feed(n.id, "shouldexecute");
        if (f.node == nullptr && f.read == nullptr) return true;
        // a flag variable read whole: stock's accessor returns it, a one-leaf bool root
        const GraphVariable* flag = f.read != nullptr && f.node == nullptr && f.read->component.empty() ? find_variable(g, f.read->variable)
                                    : f.node != nullptr && f.type->role == NodeRole::GetVariable    ? find_variable(g, f.node->variable)
                                                                                                    : nullptr;
        if (flag != nullptr && lowered_kind(flag->kind) == VarKind::Flag && !lift_kind_off("import_gate_variable_read")) {
            out.expression_roots.push_back({PortRef{full_id(n.id), "shouldexecute"}, "op:b;var " + variable_member(*flag)});
            gated = true;
            return true;
        }
        if (f.node == nullptr || (f.type->role != NodeRole::Operator && !f.type->is_expression)) {
            refused.push_back(blocking("SCR.GRAPH.WIRE", node_label(g, c, n.id) +
                                           " is gated by a variable; wire an operator or expression into 'shouldexecute'.",
                                       std::string(asset)));
            return false;
        }
        gated = wire_input(n.id, "shouldexecute");
        return gated;
    };
    const auto lower_listen_gate = [&](const GraphNode& n, NodeInstance& inst) {
        bool gated = false;
        if (!lower_gate_wire(n, gated)) return false;
        if (!gated) return true;
        for (std::size_t k = 0; k < event_count(n); ++k) {
            inst.port_values.push_back({listener_port(k, "gate.expression"), ConstValue{false, 1}});
        }
        return true;
    };
    // An On Event with one exit per event, each named by its event (graph_import's gating On Event):
    // stock keeps it as a node no thread enters, and starts each linked exit's listener at the exit's
    // target, gated by this node's `shouldexecute`.
    const auto exits_per_event = [&](const GraphNode& n) {
        if (n.type != kOnEventType || n.exits.empty() || n.exits.size() != event_count(n)) return false;
        for (std::size_t k = 0; k < n.exits.size(); ++k) {
            const auto ev = n.literals.find(listener_literal("event", k));
            if (n.exits[k].ordinal != k || ev == n.literals.end() || ev->second.bits != n.exits[k].name_hash) return false;
        }
        return true;
    };
    std::map<u32, std::vector<std::pair<const GraphNode*, u32>>> gated_at;   // target -> (On Event, exit)
    for (const ExecLink& l : g.links) {
        const GraphNode* on = g.node(l.from);
        if (on == nullptr || !exits_per_event(*on)) continue;
        const GraphNode* to = g.node(l.to);
        const NodeTypeInfo* te = to != nullptr && !to->raw ? c.find(to->type) : nullptr;
        // a plain On Event target starts the gated listener's thread at its own exit, after its own listeners
        if (te == nullptr || is_value_node(*te) || (te->role == NodeRole::OnEvent && exits_per_event(*to))) {
            refused.push_back(blocking("SCR.GRAPH.WIRE", node_label(g, c, on->id) +
                                           " leads an event to a node that cannot start its thread; link a step to it.",
                                       std::string(asset)));
            continue;
        }
        gated_at[l.to].push_back({on, l.exit});
    }
    std::map<u32, std::vector<const GraphNode*>> listen_at;   // a node -> the On Events folded onto it, in fold order
    std::set<u32> folded;
    for (const GraphEntryFold& f : g.entry_folds) {
        const GraphNode* on = g.node(f.on_event);
        const GraphNode* to = g.node(f.target);
        if (on == nullptr || to == nullptr || on->type != kOnEventType || to->raw || folded.count(f.on_event)) continue;
        if (detail::g_mutant_lower_one_fold && listen_at.count(f.target)) continue;
        // the gate is the On Event's own accessor: a gated On Event stays a node
        const Feed gate = feed(on->id, "shouldexecute");
        if (gate.node != nullptr || gate.read != nullptr) continue;
        const NodeTypeInfo* te = c.find(to->type);
        if (te == nullptr || te->is_flow || is_value_node(*te)) continue;
        const auto leads = [&](const ExecLink& l) { return l.from == f.on_event; };
        const auto first = std::find_if(g.links.begin(), g.links.end(), leads);
        if (first == g.links.end() || first->to != f.target || std::count_if(g.links.begin(), g.links.end(), leads) != 1) continue;
        listen_at[f.target].push_back(on);
        folded.insert(f.on_event);
        out.folded_listeners.emplace_back(f.on_event, f.target);
    }
    // A Set Variable storing a call's output is the call's own copy once it returns: no node of its own.
    std::map<u32, std::vector<std::pair<const GraphNode*, const FunctionParamDecl*>>> stores_of;   // call -> its stores
    std::set<u32> call_stores;
    for (const GraphNode& n : g.nodes) {
        if (const auto s = stored_call_output(g, c, n)) {
            stores_of[s->call].push_back({&n, s->param});
            call_stores.insert(n.id);
        }
    }
    for (const GraphNode* n : ordered) {
        if (n->raw) {
            emit_raw(*n->raw);
            continue;
        }
        if (folded.count(n->id) || call_stores.count(n->id)) continue;
        const NodeTypeInfo& e = *c.find(n->type);
        if (e.is_expression) lower_expression(*n, e);
        if (is_value_node(e)) continue;   // evaluated where an input reads it
        const NodeId id = full_id(n->id);
        const auto event = [&] { return n->literals.at("event").bits; };
        NodeInstance inst;
        inst.id = id;
        switch (e.role) {
            case NodeRole::OnStart:
                inst.type_class = "FLOW_AUTORUN";
                inst.port_values.push_back({"pin", ConstValue{false, 0}});
                break;
            case NodeRole::OnEvent:
                if (exits_per_event(*n)) {
                    bool gated = false;
                    inst.type_class = "FLOW_EXIT";
                    inst.port_values = {{"pin", ConstValue{false, 0}}};
                    if (!lower_gate_wire(*n, gated)) continue;
                    break;
                }
                inst.type_class = "FLOW_ONEVENT";
                inst.port_values = {{"pin", ConstValue{false, 0}}};
                if (!lower_listeners(*n, inst) || !lower_listen_gate(*n, inst)) continue;
                break;
            case NodeRole::SendEvent: {
                // component and userdata default to ~0: the values stock's unaddressed event sends carry
                const auto symbol = [&](const char* port) {
                    const auto it = n->literals.find(port);
                    return it == n->literals.end() ? ~u64{0} : it->second.bits;
                };
                inst.type_class = "FLOW_SENDEVENT";
                inst.port_values = {{"component", ConstValue{false, symbol("component")}}, {"userdata", ConstValue{false, symbol("userdata")}},
                                    {"pin", ConstValue{false, 0}}};
                // a computed event name is what the node's `name` accessor returns, called before the actor is read
                const std::size_t edges = out.data_edges.size(), roots = out.expression_roots.size(), reads = out.variable_port_edges.size();
                if (wire_input(n->id, "event")) {
                    // a variable wired in is read by the accessor too: Send Event's body reads no variable but its actor
                    if (out.variable_port_edges.size() > reads) {
                        out.variable_port_edges.resize(reads);
                        const Feed f = feed(n->id, "event");
                        const GraphVariable* from = find_variable(g, f.node != nullptr ? f.node->variable : f.read->variable);
                        if (from == nullptr) {
                            refused.push_back(blocking("SCR.GRAPH.WIRE", node_label(g, c, n->id) + " -> 'event' reads a variable the graph does not list.",
                                                       std::string(asset)));
                            continue;
                        }
                        out.expression_roots.push_back({PortRef{id, "name"}, "op:q;var " + variable_member(*from)});
                    }
                    for (std::size_t i = edges; i < out.data_edges.size(); ++i) out.data_edges[i].dst.port = "name";
                    for (std::size_t i = roots; i < out.expression_roots.size(); ++i) out.expression_roots[i].dst.port = "name";
                    inst.port_values.push_back({"name.expression", ConstValue{false, 1}});
                } else {
                    inst.port_values.insert(inst.port_values.begin(), {"name", ConstValue{false, event()}});
                }
                if (const auto inl = n->literals.find("dispatch.inline"); inl != n->literals.end() && inl->second.bits != 0) {
                    inst.port_values.push_back({"dispatch.inline", ConstValue{false, 1}});
                }
                wire_input(n->id, "actor");   // validate() refused a computed actor
                break;
            }
            case NodeRole::Branch:
                inst.type_class = "FLOW_BRANCH";
                inst.port_values = {{"pin_true", ConstValue{false, kBranchTrueHash}},
                                    {"pin_false", ConstValue{false, kBranchFalseHash}}};
                if (const auto negate = n->literals.find("negate"); negate != n->literals.end() && negate->second.bits != 0) {
                    inst.port_values.push_back({"negate", ConstValue{false, 1}});
                }
                if (const Feed f = feed(n->id, "condition");
                    wire_input(n->id, "condition") && f.node != nullptr && (f.type->role == NodeRole::Operator || f.type->is_expression)) {
                    inst.port_values.push_back({"condition.expression", ConstValue{false, 1}});
                } else if (const auto from = n->literals.find("condition.fparam"); from != n->literals.end()) {
                    out.expression_roots.push_back({PortRef{id, "condition"}, "op:b;fparam b " + std::to_string(from->second.bits)});
                    inst.port_values.push_back({"condition.expression", ConstValue{false, 1}});
                }
                break;
            case NodeRole::WaitUntil:
                inst.type_class = "FLOW_WAITUNTIL";
                inst.port_values = {{"pin", ConstValue{false, 0}}};
                if (const Feed f = feed(n->id, "condition");
                    wire_input(n->id, "condition") && f.node != nullptr && (f.type->role == NodeRole::Operator || f.type->is_expression)) {
                    inst.port_values.push_back({"condition.expression", ConstValue{false, 1}});
                } else if (const auto from = n->literals.find("condition.fparam"); from != n->literals.end()) {
                    out.expression_roots.push_back({PortRef{id, "condition"}, "op:b;fparam b " + std::to_string(from->second.bits)});
                    inst.port_values.push_back({"condition.expression", ConstValue{false, 1}});
                }
                break;
            case NodeRole::Switch: {
                // the port order apply_flow_facts gives a lifted switch
                const auto symbol = [&](const std::string& port) {
                    const auto it = n->literals.find(port);
                    return it == n->literals.end() ? u64{0} : it->second.bits;
                };
                const std::size_t cases = switch_case_count(*n);
                inst.type_class = "FLOW_SWITCH";
                inst.port_values = {{"switch.default", ConstValue{false, symbol("default")}}, {"switch.count", ConstValue{false, cases}}};
                for (std::size_t i = 0; i < cases; ++i) {
                    inst.port_values.push_back({"switch.key." + std::to_string(i), ConstValue{false, symbol(switch_case_port(i, "key"))}});
                    inst.port_values.push_back({"switch.pin." + std::to_string(i), ConstValue{false, symbol(switch_case_port(i, "pin"))}});
                }
                // validate() refused an unfed value. Stock keys a computed switch on its `condition` accessor.
                const Feed f = feed(n->id, "value");
                const std::size_t edges = out.data_edges.size(), roots = out.expression_roots.size();
                if (wire_input(n->id, "value") && f.node != nullptr && (f.type->role == NodeRole::Operator || f.type->is_expression)) {
                    for (std::size_t i = edges; i < out.data_edges.size(); ++i) out.data_edges[i].dst.port = "condition";
                    for (std::size_t i = roots; i < out.expression_roots.size(); ++i) out.expression_roots[i].dst.port = "condition";
                    inst.port_values.push_back({"value.expression", ConstValue{false, 1}});
                } else if (const auto from = n->literals.find("value.fparam"); from != n->literals.end()) {
                    out.expression_roots.push_back({PortRef{id, "condition"}, "op:q;fparam q " + std::to_string(from->second.bits)});
                    inst.port_values.push_back({"value.expression", ConstValue{false, 1}});
                }
                break;
            }
            case NodeRole::PassThrough:
                inst.type_class = "FLOW_NOBODY";
                for (const CatalogPort& p : node_ports(g, c, n->id)) {
                    if (!p.output) wire_input(n->id, p.name);
                }
                break;
            case NodeRole::While:
                inst.type_class = "FLOW_WHILE";
                if (const Feed f = feed(n->id, "condition");
                    wire_input(n->id, "condition") && f.node != nullptr && (f.type->role == NodeRole::Operator || f.type->is_expression)) {
                    inst.port_values.push_back({"condition.expression", ConstValue{false, 1}});
                } else if (const auto from = n->literals.find("condition.fparam"); from != n->literals.end()) {
                    out.expression_roots.push_back({PortRef{id, "condition"}, "op:b;fparam b " + std::to_string(from->second.bits)});
                    inst.port_values.push_back({"condition.expression", ConstValue{false, 1}});
                } else if (const auto set = n->literals.find("condition"); set != n->literals.end()) {
                    inst.port_values.push_back({"condition", ConstValue{false, set->second.bits != 0 ? u64{1} : u64{0}}});
                }
                break;
            case NodeRole::Toggle:
                inst.type_class = "FLOW_TOGGLE";
                break;
            case NodeRole::WaitEvent:
                inst.type_class = "FLOW_WAITEVENT";
                inst.port_values = {{"event", ConstValue{false, event()}}};
                lower_actor_filter(*n, inst, "actor", "actor", "actor_const");   // a refusal is recorded
                break;
            case NodeRole::Repeat:
                inst.type_class = "FLOW_REPEAT";
                if (const Feed f = feed(n->id, "value"); const std::string* counted = count_variable(f)) {
                    // stock reads the variable through the node's own `value` accessor, before every run
                    out.expression_roots.push_back({PortRef{id, "value"}, "op:i;var " + variable_member(*find_variable(g, *counted))});
                    inst.port_values.push_back({"value.expression", ConstValue{false, 1}});
                } else if (wire_input(n->id, "value") && f.node != nullptr && (f.type->role == NodeRole::Operator || f.type->is_expression)) {
                    inst.port_values.push_back({"value.expression", ConstValue{false, 1}});
                } else if (const auto count = n->literals.find("value"); count != n->literals.end()) {
                    inst.port_values.push_back({"bound", ConstValue{false, count->second.bits}});
                }
                break;
            case NodeRole::SetVariableByName: {
                // the port order apply_flow_facts gives a lifted one; its count is written once the variables are known
                const auto value = n->literals.find("value");
                inst.type_class = "FLOW_SETBYNAME";
                inst.port_values = {{"byname.kind", ConstValue{false, static_cast<u64>(VarKind::Flag)}},
                                    {"byname.size", ConstValue{false, detail::var_size(VarKind::Flag)}},
                                    {"byname.value", ConstValue{false, value != n->literals.end() && value->second.bits != 0 ? 1u : 0u}},
                                    {"delayinit", ConstValue{false, 1}}};
                if (feed(n->id, "name").node != nullptr && wire_input(n->id, "name")) break;
                DagWriter dag(g, c);
                if (const auto body = dag.input_body(n->id, *find_port(g, c, n->id, "name", false))) {
                    out.expression_roots.push_back({PortRef{id, "name"}, *body});
                }
                break;
            }
            case NodeRole::Limit:
            case NodeRole::Join:
                inst.type_class = n->type == kLimitType ? "FLOW_LIMIT" : "FLOW_JOIN";
                if (const auto count = n->literals.find("count"); count != n->literals.end()) {
                    inst.port_values = {{"count", ConstValue{false, count->second.bits}}};
                }
                break;
            case NodeRole::Shuffle: {
                // the port order apply_flow_facts gives a lifted shuffle
                const auto reshuffle = n->literals.find("reshuffle");
                inst.type_class = "FLOW_SHUFFLE";
                inst.port_values = {{"shuffle.count", ConstValue{false, flow_outputs(*n, e)}},
                                    {"shuffle.reshuffle", ConstValue{false, reshuffle == n->literals.end() ? 0 : reshuffle->second.bits}}};
                break;
            }
            case NodeRole::Random:
                inst.type_class = "FLOW_RANDOM";
                inst.port_values = {{"random.count", ConstValue{false, flow_outputs(*n, e)}}};
                break;
            case NodeRole::ForLoop:
                inst.type_class = "FLOW_FORLOOP";
                if (const Feed f = feed(n->id, "count"); const std::string* counted = count_variable(f)) {
                    // stock reads the variable through the loop's own `count` accessor
                    out.expression_roots.push_back({PortRef{id, "count"}, "op:i;var " + variable_member(*find_variable(g, *counted))});
                    inst.port_values.push_back({"count.expression", ConstValue{false, 1}});
                } else if (wire_input(n->id, "count") && f.node != nullptr && (f.type->role == NodeRole::Operator || f.type->is_expression)) {
                    inst.port_values.push_back({"count.expression", ConstValue{false, 1}});
                } else if (const auto count = n->literals.find("count"); count != n->literals.end()) {
                    inst.port_values.push_back({"bound", ConstValue{false, count->second.bits}});
                }
                break;
            case NodeRole::Fork: {
                inst.type_class = "FLOW_FORK";
                inst.port_values = {{"pin", ConstValue{false, 0}}, {"fork.pin", ConstValue{false, 1}}};
                // every exit after 0 forks a thread
                u64 forks = 0;
                for (const CatalogExit& x : node_exits(*n, e)) forks = std::max<u64>(forks, x.ordinal);
                if (forks > 1) inst.port_values.push_back({"fork.count", ConstValue{false, forks}});
                break;
            }
            case NodeRole::End:
            case NodeRole::FunctionEntry: {
                // stock ends a thread through a named pin now and then; an End carries it as its symbol literal 'pin'
                const auto pin = n->literals.find("pin");
                const bool named = pin != n->literals.end() && pin->second.type == PinType::Symbol && !detail::g_mutant_end_pin_zero;
                inst.type_class = "FLOW_EXIT";
                inst.port_values.push_back({"pin", ConstValue{false, named ? pin->second.bits : 0}});
                break;
            }
            case NodeRole::OnInitialize:
                inst.type_class = "FLOW_EXIT";
                inst.port_values = {{"pin", ConstValue{false, 0}}, {"entry.initialize", ConstValue{false, 1}}};
                break;
            case NodeRole::OnRun:
                inst.type_class = "FLOW_EXIT";
                inst.port_values = {{"pin", ConstValue{false, 0}}, {"entry.run", ConstValue{false, 1}}};
                break;
            case NodeRole::OnCheckpoint: {
                const auto checkpoint = n->literals.find("checkpoint");
                inst.type_class = "FLOW_EXIT";
                inst.port_values = {{"pin", ConstValue{false, 0}},
                                    {"entry.checkpoint", ConstValue{false, checkpoint == n->literals.end() ? 0 : checkpoint->second.bits}}};
                break;
            }
            case NodeRole::CustomStep: {
                inst.type_class = std::string(kCustomStepClass);
                for (const auto& [port, literal] : n->literals) {
                    const auto at = parse_step_line_port(port);
                    if (!at) continue;
                    if (literal.type == PinType::Actor) {
                        const std::optional<u64> nodeid = lowered_actor(doc, literal);
                        if (nodeid) inst.port_values.push_back({port, ConstValue{false, *nodeid}});
                    } else if (is_step_line_setting(at->field) || !is_text(literal.type)) {
                        inst.port_values.push_back({port, ConstValue{false, literal.bits}});
                    } else {
                        inst.port_values.push_back({port, *literal_value(literal)});
                    }
                }
                for (const CatalogPort& p : node_ports(g, c, n->id)) wire_input(n->id, p.name);
                break;
            }
            case NodeRole::CallFunction: {
                inst.type_class = "FLOW_CALLFUNCTION";
                const GraphFunction& f = *find_function(g, n->variable);
                for (const auto& [store, param] : stores_of[n->id]) {
                    const std::string port = "out" + argument_port(*param).substr(3);
                    if (const auto returned = store->literals.find("output.fparam"); returned != store->literals.end() && store->type != kSetVariableType) {
                        inst.port_values.push_back({port + ".fparam", ConstValue{false, returned->second.bits}});
                    } else {
                        out.variable_port_edges.push_back({referent(store->variable), PortRef{id, port}});
                    }
                }
                for (const FunctionParamDecl& p : f.params) {
                    const std::string port = argument_port(p);
                    const Feed fd = feed(n->id, p.name);
                    const bool computed = fd.node != nullptr && fd.read == nullptr && !fd.node->raw && fd.type->role != NodeRole::GetVariable;
                    const std::string_view axes = vector_components(p.kind);
                    const bool by_component = fd.node == nullptr && fd.read == nullptr && std::any_of(axes.begin(), axes.end(), [&](char axis) {
                        const Feed one = feed(n->id, p.name + "." + axis);
                        return one.node != nullptr || one.read != nullptr;
                    });
                    if (by_component || (computed && !axes.empty())) {
                        // the call's own accessor computes the vector: a root per component on stock's params input
                        const std::size_t edges = out.data_edges.size(), roots = out.expression_roots.size();
                        bool lowered = true;
                        if (by_component) {
                            for (const char axis : axes) lowered = lower_component(n->id, p.name + "." + axis) && lowered;
                        } else {
                            lowered = wire_input(n->id, p.name);
                        }
                        if (!lowered || out.data_edges.size() != edges || out.expression_roots.size() != roots + axes.size()) {
                            refused.push_back(blocking("SCR.GRAPH.CALL_ARGUMENT", node_label(g, c, n->id) + " -> '" + p.name +
                                                           "' is computed as a value the call cannot pass.", std::string(asset)));
                            continue;
                        }
                        const std::string input = detail::vector_param_input(static_cast<std::size_t>(&p - f.params.data()), p.kind);
                        for (std::size_t k = 0; k < axes.size(); ++k) out.expression_roots[roots + k].dst.port = input + "." + axes[k];
                        inst.port_values.push_back({port + ".components", ConstValue{false, n->literals.contains(p.name + ".separate") ? detail::kSeparateDivides : u64{1}}});
                        continue;
                    }
                    if (computed || n->literals.count(p.name + ".accessor")) {
                        // the call's own accessor evaluates the wire on stock's params input
                        const detail::ExternalParamKind* kind = detail::param_kind(p.kind);
                        const std::size_t edges = out.data_edges.size(), roots = out.expression_roots.size();
                        if (kind == nullptr || !wire_input(n->id, p.name)) {
                            refused.push_back(blocking("SCR.GRAPH.CALL_ARGUMENT", node_label(g, c, n->id) + " -> '" + p.name +
                                                           "' is computed as a value the call cannot pass.", std::string(asset)));
                            continue;
                        }
                        const std::string input = detail::external_param_input(static_cast<std::size_t>(&p - f.params.data()), *kind);
                        for (std::size_t edge = edges; edge < out.data_edges.size(); ++edge) out.data_edges[edge].dst.port = input;
                        for (std::size_t root = roots; root < out.expression_roots.size(); ++root) out.expression_roots[root].dst.port = input;
                        inst.port_values.push_back({port + ".expression", ConstValue{false, static_cast<u64>(kind->type_code)}});
                    } else if (fd.node != nullptr || fd.read != nullptr) {
                        out.variable_port_edges.push_back({referent(fd.node != nullptr ? fd.node->variable : fd.read->variable), PortRef{id, port}});
                        if (n->literals.count(p.name + ".nodeid")) inst.port_values.push_back({port + ".nodeid", ConstValue{false, 1}});
                    } else if (const auto from = n->literals.find(p.name + ".fparam"); from != n->literals.end()) {
                        inst.port_values.push_back({port + ".fparam", ConstValue{false, from->second.bits}});
                    } else if (const auto lit = n->literals.find(p.name); lit != n->literals.end() && lit->second.type == PinType::Actor) {
                        // the literal names the editor's actor; the parameter takes that actor's level node id
                        const std::optional<u64> nodeid = lowered_actor(doc, lit->second);
                        if (!nodeid) {
                            refused.push_back(blocking("SCR.GRAPH.MISSING_ACTOR", node_label(g, c, n->id) + " passes '" + p.name +
                                                           "' an actor that is not in the level; pick another.", std::string(asset)));
                            continue;
                        }
                        inst.port_values.push_back({port, ConstValue{false, *nodeid}});
                    } else if (lit != n->literals.end() && lit->second.type == PinType::FixedText) {
                        if (const auto text = literal_value(lit->second)) inst.port_values.push_back({port, *text});
                    } else if (lit != n->literals.end()) {
                        const u32 size = kind_size(p.kind);
                        const u64 mask = size >= 8 ? ~u64{0} : (u64{1} << (8 * size)) - 1;
                        inst.port_values.push_back({port, ConstValue{false, lit->second.bits & mask}});
                    } else {
                        // a constant vector argument, one Real literal per component (`<param>.x`)
                        for (const char axis : vector_components(p.kind)) {
                            const auto component = n->literals.find(p.name + "." + axis);
                            if (component != n->literals.end()) {
                                inst.port_values.push_back({port + "." + axis, ConstValue{false, component->second.bits & 0xffffffffu}});
                            }
                        }
                    }
                }
                inst.port_values.push_back({"call.function", ConstValue{false, function_hash(f)}});
                break;
            }
            case NodeRole::SetParam: {
                inst.type_class = "FLOW_SETPARAM";
                const auto output = n->literals.find("output.fparam");
                inst.port_values.push_back({"param.offset", ConstValue{false, output == n->literals.end() ? 0 : output->second.bits}});
                if (const VectorFunctionOutput* vector = vector_function_output(n->type)) {
                    const std::string_view axes = vector_components(vector->kind);
                    inst.port_values.push_back({"param.size", ConstValue{false, 4 * axes.size()}});
                    const bool literals = std::all_of(axes.begin(), axes.end(), [&](char axis) {
                        const std::string port = std::string("value.") + axis;
                        const Feed f = feed(n->id, port);
                        return n->literals.count(port) != 0 && f.node == nullptr && f.read == nullptr;
                    });
                    if (literals && !n->delayinit.value_or(false)) {
                        // unwired constants: stock stores each lane's bits with no delayed-init yield
                        inst.port_values.push_back({"param.type", ConstValue{false, static_cast<u64>('v')}});
                        for (const char axis : axes) {
                            const std::string port = std::string("value.") + axis;
                            inst.port_values.push_back({port, ConstValue{false, n->literals.at(port).bits & 0xFFFFFFFFull}});
                        }
                        break;
                    }
                    // otherwise the node's accessor computes every component, then yields and stores the vector
                    inst.port_values.push_back({"delayinit", ConstValue{false, 1}});
                    for (const char axis : axes) {
                        if (!lower_component(n->id, std::string("value.") + axis)) break;
                    }
                    break;
                }
                const ScalarFunctionOutput* scalar = scalar_function_output(n->type);
                inst.port_values.push_back({"param.size", ConstValue{false, scalar != nullptr ? scalar->size : kMaxVariableText + 1}});
                const Feed value_feed = feed(n->id, "value");
                const auto literal = n->literals.find("value");
                if (scalar != nullptr && literal != n->literals.end() && value_feed.node == nullptr && value_feed.read == nullptr &&
                    !n->literals.count("value.fparam")) {
                    // an unwired value: stock stores its bits with no delayed-init yield
                    const u64 mask = scalar->size == 8 ? ~u64{0} : (u64{1} << (8 * scalar->size)) - 1;
                    inst.port_values.push_back({"param.type", ConstValue{false, static_cast<u64>(scalar->op_type)}});
                    inst.port_values.push_back({"value", ConstValue{false, literal->second.bits & mask}});
                    break;
                }
                inst.port_values.push_back({"delayinit", ConstValue{false, 1}});
                if (const auto from = n->literals.find("value.fparam"); from != n->literals.end()) {
                    // stock reads a parameter through the node's accessor; a text one stops at the terminator
                    const std::string t(1, scalar != nullptr ? scalar->op_type : 's');
                    out.expression_roots.push_back({PortRef{id, "value"}, "op:" + t + ";fparam " + t + " " + std::to_string(from->second.bits)});
                } else {
                    wire_input(n->id, "value");
                }
                break;
            }
            case NodeRole::SetVariable: {
                // No class: the lift's shape for a set-variable that always writes; FLOW_SETVARIABLE is the
                // delayed-init form, which holds its write while the initialize pass asks for a delay.
                inst.type_class.clear();
                if (const std::optional<VariableListenerStart>& l = n->listener) {
                    if (std::none_of(g.nodes.begin(), g.nodes.end(), [&](const GraphNode& s) { return s.id == l->start; })) {
                        refused.push_back(blocking("SCR.GRAPH.LISTENER_START", node_label(g, c, n->id) +
                                                       " starts its variable's change listener at node " + std::to_string(l->start) +
                                                       ", which is no longer in the graph."));
                    }
                    inst.port_values.push_back({"delegate.node", ConstValue{false, l->node}});
                    inst.port_values.push_back({"delegate.key", ConstValue{false, l->key}});
                    inst.port_values.push_back({"delegate.start", ConstValue{false, full_id(l->start).raw}});
                }
                if (waits_for_delayinit(g, c, n->id)) {
                    inst.type_class = "FLOW_SETVARIABLE";
                    inst.port_values.push_back({"delayinit", ConstValue{false, 1}});
                }
                if (n->clip) set_clip_window(inst, *n->clip);
                const GraphVariable& v = *find_variable(g, n->variable);
                VariableWriteEdge w{"execute_node_" + hex(id.raw), {}, referent(v.name)};
                const Feed f = feed(n->id, "value");
                const auto param = n->literals.find("value.fparam");
                if (param != n->literals.end() && v.kind == VarKind::String) {
                    // stock reads a text parameter through the node's accessor, which stops at the terminator
                    w.source.kind = PlaceKind::Expression;
                    w.source.name = "expression_" + hex(id.raw) + "_value";
                    out.expression_roots.push_back({PortRef{id, "value"}, "op:s;fparam s " + std::to_string(param->second.bits)});
                } else if (param != n->literals.end()) {
                    w.source.kind = PlaceKind::Param;
                    w.source.bits = param->second.bits;
                    // a node-id parameter into an actor: codegen_vars stores stock's nodeid and -1 index words
                    w.source.width = v.kind == VarKind::Actor && n->literals.contains("value.fparam.nodeid") ? 8 : detail::var_size(v.kind);
                } else if (const std::string_view table_axes = vector_components(v.kind);
                           table_axes.size() > 2 && f.node == nullptr && f.read == nullptr &&
                           std::all_of(table_axes.begin(), table_axes.end(), [&](char axis) {
                               const std::string port = std::string("value.") + axis;
                               const auto lit = n->literals.find(port);
                               return lit != n->literals.end() && lit->second.type == PinType::Real &&
                                      feed(n->id, port).node == nullptr && feed(n->id, port).read == nullptr;
                           })) {
                    // stock copies a constant vector out of its constant table
                    std::vector<u8> lanes(4 * table_axes.size());
                    for (std::size_t lane = 0; lane < table_axes.size(); ++lane) {
                        const u64 bits = n->literals.at(std::string("value.") + table_axes[lane]).bits;
                        for (unsigned i = 0; i < 4; ++i) lanes[4 * lane + i] = static_cast<u8>(bits >> (8 * i));
                    }
                    w.source.kind = PlaceKind::RData;
                    w.source.width = static_cast<u32>(lanes.size());
                    w.source.bits = next_pool_key++;
                    out.literal_pool.emplace(w.source.bits, std::move(lanes));
                } else if (const auto parts = variable_parts(v.kind);
                           f.node == nullptr && f.read == nullptr && std::any_of(parts.begin(), parts.end(), [&](std::string_view part) {
                               const std::string port = "value." + std::string(part);
                               return n->literals.count(port) != 0 || n->literals.count(port + ".fparam") != 0 ||
                                      feed(n->id, port).node != nullptr || feed(n->id, port).read != nullptr;
                           })) {
                    w.source.kind = PlaceKind::Expression;
                    w.source.name = "expression_" + hex(id.raw) + "_value";
                    bool lowered = true;
                    for (const std::string_view part : parts) lowered = lower_component(n->id, "value." + std::string(part)) && lowered;
                    if (!lowered) break;
                } else if (f.node != nullptr && (f.type->role == NodeRole::Operator || f.type->is_expression)) {
                    if (!wire_input(n->id, "value")) break;
                    w.source.kind = PlaceKind::Expression;
                    w.source.name = "expression_" + hex(id.raw) + "_value";
                    // stock stores a symbol output (a node id) into an actor as its nodeid with -1 index words
                    // (codegen_vars); an actor output is copied whole
                    if (const auto from = find_port(g, c, f.node->id, f.link->out_port, true);
                        v.kind == VarKind::Actor && from && from->type == PinType::Symbol)
                        w.source.width = 8;
                } else if (f.node != nullptr || f.read != nullptr) {
                    w.source.kind = PlaceKind::Referent;
                    w.source.referent = referent(f.node != nullptr ? f.node->variable : f.read->variable);
                } else if (const auto text = n->literals.find("value"); v.kind == VarKind::String && text != n->literals.end()) {
                    // the string a set-variable node stores is a text in the literal pool
                    Literal lit = text->second;
                    lit.type = PinType::FixedText;
                    lit.empty_text = lit.empty_text || lit.text.empty();
                    w.source.kind = PlaceKind::RData;
                    w.source.bits = literal_value(lit)->bits;
                } else if (const auto pair = n->literals.find("value"); v.kind == VarKind::Real2 && pair != n->literals.end() &&
                                                                        pair->second.type == PinType::Real2) {
                    // stock copies a constant real2 out of its constant table
                    std::vector<u8> lanes(8);
                    for (unsigned i = 0; i < 8; ++i) lanes[i] = static_cast<u8>(pair->second.bits >> (8 * i));
                    w.source.kind = PlaceKind::RData;
                    w.source.width = 8;
                    w.source.bits = next_pool_key++;
                    out.literal_pool.emplace(w.source.bits, std::move(lanes));
                } else if (set_actor_literal(*n, v)) {
                    // stock stores the no-actor pattern {gamespace -1, idx -1, genidx 0xFFFF} lane by lane, then the node id
                    struct Lane { u64 bits; u32 width, at; };
                    static constexpr Lane kNoActor[] = {{~u64{0}, 8, 0}, {0xFFFFFFFFull, 4, 8}, {0xFFFFull, 4, 12}};
                    for (const Lane& l : kNoActor) {
                        VariableWriteEdge lane = w;
                        lane.source.kind = PlaceKind::Const;
                        lane.source.bits = l.bits;
                        lane.source.width = l.width;
                        lane.source.at = l.at;
                        out.variable_writes.push_back(std::move(lane));
                    }
                    w.source.kind = PlaceKind::Const;
                    w.source.bits = literal_value(n->literals.at("value"))->bits;
                    w.source.width = 8;
                    w.source.at = 16;
                } else {
                    const auto lit = n->literals.find("value");
                    const u64 bits = lit == n->literals.end() ? 0 : lit->second.bits;
                    w.source.kind = PlaceKind::Const;
                    w.source.width = kind_size(v.kind);
                    w.source.bits = w.source.width == 8 ? bits : w.source.width == 1 ? bits & 0xFF : bits & 0xFFFFFFFFull;
                }
                out.variable_writes.push_back(std::move(w));
                break;
            }
            case NodeRole::CallExternal: {
                inst.type_class = "FLOW_CALLEXTERNAL";
                const auto literal = [&](const char* port, u64 fallback) {
                    const auto it = n->literals.find(port);
                    return it == n->literals.end() ? fallback : it->second.bits;
                };
                if (const Feed f = feed(n->id, "actor"); f.read != nullptr) {
                    out.variable_port_edges.push_back({referent(f.read->variable), PortRef{id, "external.actor"}});
                } else if (f.node != nullptr && !f.node->raw && f.type != nullptr && f.type->is_expression) {
                    // codegen calls the node's actor accessor, which evaluates the wired expression
                    inst.port_values.push_back({"external.actor.expression", ConstValue{false, 1}});
                    if (!wire_input(n->id, "actor")) break;
                } else if (const auto node_param = n->literals.find("actor.nodefparam"); node_param != n->literals.end()) {
                    // the named node whose id is this parameter of the enclosing function
                    inst.port_values.push_back({"external.actor.nodefparam", ConstValue{false, node_param->second.bits}});
                } else if (const auto actor_param = n->literals.find("actor.fparam"); actor_param != n->literals.end()) {
                    // the enclosing function's actor parameter: the node's actor accessor reads it, the call copies it
                    inst.port_values.push_back({"external.actor.fparam", ConstValue{false, actor_param->second.bits}});
                    out.expression_roots.push_back({PortRef{id, "actor"}, "op:a;fparam a " + std::to_string(actor_param->second.bits)});
                } else if (const auto actor = n->literals.find("actor"); actor != n->literals.end()) {
                    // the literal names the editor's actor; the call takes that actor's level node id
                    const std::optional<u64> nodeid = lowered_actor(doc, actor->second);
                    if (!nodeid) {
                        refused.push_back(blocking("SCR.GRAPH.MISSING_ACTOR", node_label(g, c, n->id) +
                                                       " calls into an actor that is not in the level; pick another.", std::string(asset)));
                        break;
                    }
                    inst.port_values.push_back({"external.actor", ConstValue{false, *nodeid}});
                }
                std::map<std::size_t, std::pair<u64, std::string>> args;   // position -> parameter hash, port
                for (const auto& [port, lit] : n->literals) {
                    const std::string base = port.ends_with(".fparam") ? port.substr(0, port.size() - 7) : port;
                    if (const auto arg = parse_external_arg_port(base)) args[arg->first] = {arg->second, base};
                    if (const std::string vector = external_vector_arg(port); !vector.empty()) {
                        const auto arg = parse_external_arg_port(vector);
                        args[arg->first] = {arg->second, vector};
                    }
                }
                for (const VariableRead& r : g.reads) {
                    if (const auto arg = r.node == n->id ? parse_external_arg_port(r.port) : std::nullopt) args[arg->first] = {arg->second, r.port};
                }
                for (const DataLink& l : g.data) {
                    const auto arg = l.to == n->id ? parse_external_arg_port(l.in_port) : std::nullopt;
                    if (arg && (g.node(l.from)->raw || c.find(g.node(l.from)->type)->role != NodeRole::GetVariable)) args[arg->first] = {arg->second, l.in_port};
                }
                inst.port_values.push_back({"external.function", ConstValue{false, literal("function", 0)}});
                if (const Feed target = feed(n->id, "target"); target.read != nullptr) {
                    out.variable_port_edges.push_back({referent(target.read->variable), PortRef{id, "external.target"}});
                } else {
                    inst.port_values.push_back({"external.target", ConstValue{false, literal("target", ~u64{0})}});
                }
                inst.port_values.insert(inst.port_values.end(), {{"external.wait", ConstValue{false, literal("wait", 0) != 0 ? 1u : 0u}},
                                                                 {"external.count", ConstValue{false, args.size()}}});
                if (literal("flag", 0) != 0) inst.port_values.push_back({"external.flag", ConstValue{false, 1}});
                std::size_t k = 0;
                for (const auto& [position, arg] : args) {
                    const std::size_t index = k++;
                    const std::string port = "external.arg." + std::to_string(index);
                    inst.port_values.push_back({port + ".name", ConstValue{false, arg.first}});
                    if (const auto vector = n->literals.find(arg.second + ".vector"); vector != n->literals.end()) {
                        // the call's own accessor computes the vector: a root per component on stock's params input
                        const VarKind kind = static_cast<VarKind>(vector->second.bits);
                        const std::string input = detail::vector_param_input(index, kind);
                        const std::string_view axes = vector_components(kind);
                        const std::size_t edges = out.data_edges.size(), roots = out.expression_roots.size();
                        bool lowered = !input.empty();
                        for (const char axis : axes) lowered = lowered && lower_component(n->id, arg.second + "." + axis);
                        if (!lowered || out.data_edges.size() != edges || out.expression_roots.size() != roots + axes.size()) {
                            refused.push_back(blocking("SCR.GRAPH.CALL_ARGUMENT", node_label(g, c, n->id) + " -> '" + arg.second +
                                                           "' is computed as a value the call cannot pass.", std::string(asset)));
                            break;
                        }
                        for (std::size_t lane = 0; lane < axes.size(); ++lane) out.expression_roots[roots + lane].dst.port = input + "." + axes[lane];
                        inst.port_values.push_back({port + ".size", ConstValue{false, detail::var_size(kind)}});
                        inst.port_values.push_back({port + ".components", ConstValue{false, vector->second.bits}});
                        continue;
                    }
                    const Feed f = feed(n->id, arg.second);
                    if (f.read == nullptr && f.link != nullptr) {
                        // the call's own accessor evaluates the wire on stock's params input
                        const auto from = find_port(g, c, f.node->id, f.link->out_port, true);
                        const detail::ExternalParamKind* kind =
                            detail::marked_param_kind(from ? detail::external_param_kind(type_code_of(from->type)) : nullptr, n->literals.count(arg.second + ".flag") != 0);
                        const std::size_t edges = out.data_edges.size(), roots = out.expression_roots.size();
                        // a vector goes to the call whole, as one wire
                        const bool whole = kind != nullptr && from->type == PinType::Vector && f.type->is_expression;
                        if (whole) out.data_edges.push_back({PortRef{full_id(f.node->id), f.link->out_port}, PortRef{id, arg.second}});
                        if (kind == nullptr || (!whole && !wire_input(n->id, arg.second))) {
                            refused.push_back(blocking("SCR.GRAPH.CALL_ARGUMENT", node_label(g, c, n->id) + " -> '" + arg.second +
                                                           "' is computed as a value the call cannot pass.", std::string(asset)));
                            break;
                        }
                        const std::string input = detail::external_param_input(index, *kind);
                        for (std::size_t edge = edges; edge < out.data_edges.size(); ++edge) out.data_edges[edge].dst.port = input;
                        for (std::size_t root = roots; root < out.expression_roots.size(); ++root) out.expression_roots[root].dst.port = input;
                        inst.port_values.push_back({port + ".size", ConstValue{false, kind->size}});
                        inst.port_values.push_back({port + ".expression", ConstValue{false, static_cast<u64>(kind->type_code)}});
                    } else if (f.read != nullptr) {
                        const GraphVariable* v = find_variable(g, f.read->variable);
                        const detail::ExternalParamKind* accessor = detail::marked_param_kind(
                            v != nullptr && n->literals.count(arg.second + ".accessor") ? detail::external_param_kind(variable_type_code(v->kind)) : nullptr,
                            n->literals.count(arg.second + ".flag") != 0);
                        if (accessor != nullptr) {
                            // the call's own accessor on stock's params input returns the variable
                            const std::string t(1, param_type_char(pin_type_of_code(accessor->type_code)));
                            out.expression_roots.push_back({PortRef{id, detail::external_param_input(index, *accessor)},
                                                            "op:" + t + ";var " + referent(f.read->variable).name});
                            inst.port_values.push_back({port + ".size", ConstValue{false, accessor->size}});
                            inst.port_values.push_back({port + ".expression", ConstValue{false, static_cast<u64>(accessor->type_code)}});
                            continue;
                        }
                        // an actor variable goes whole: gamespace, idx and nodeid; a vector one: each of its lanes
                        const u32 size = v == nullptr                          ? 0u
                                         : v->kind == VarKind::Actor             ? 24u
                                         : !vector_components(v->kind).empty() ? 4u * static_cast<u32>(vector_components(v->kind).size())
                                                                               : kind_size(v->kind);
                        inst.port_values.push_back({port + ".size", ConstValue{false, size}});
                        out.variable_port_edges.push_back({referent(f.read->variable), PortRef{id, port}});
                    } else if (const auto from = n->literals.find(arg.second + ".fparam"); from != n->literals.end()) {
                        // the caller's own parameter, read by the call's accessor on stock's params input
                        const detail::ExternalParamKind* kind =
                            detail::marked_param_kind(detail::external_param_kind(type_code_of(from->second.type)), n->literals.count(arg.second + ".flag") != 0);
                        if (kind == nullptr) {
                            refused.push_back(blocking("SCR.GRAPH.CALL_ARGUMENT", node_label(g, c, n->id) + " -> '" + arg.second +
                                                           "' passes a parameter the call cannot pass.", std::string(asset)));
                            break;
                        }
                        const std::string t(1, param_type_char(from->second.type));
                        out.expression_roots.push_back({PortRef{id, detail::external_param_input(index, *kind)},
                                                        "op:" + t + ";fparam " + t + " " + std::to_string(from->second.bits)});
                        inst.port_values.push_back({port + ".size", ConstValue{false, kind->size}});
                        inst.port_values.push_back({port + ".expression", ConstValue{false, static_cast<u64>(kind->type_code)}});
                    } else if (const Literal& lit = n->literals.at(arg.second); is_text(lit.type)) {
                        // the call passes the address of a 64-byte buffer holding the text
                        Literal text = lit;
                        text.empty_text = true;   // an empty text is still a buffer the call passes
                        inst.port_values.push_back({port + ".size", ConstValue{false, kMaxVariableText + 1}});
                        inst.port_values.push_back({port, *literal_value(text)});
                    } else {
                        const u32 size = lit.type == PinType::Bool ? 1 : lit.type == PinType::Symbol ? 8 : 4;
                        inst.port_values.push_back({port + ".size", ConstValue{false, size}});
                        inst.port_values.push_back({port, ConstValue{false, size == 8 ? lit.bits : lit.bits & ((u64{1} << (8 * size)) - 1)}});
                    }
                }
                std::map<std::size_t, const VariableRead*> outputs;
                for (const VariableRead& r : g.reads) {
                    if (const auto output = r.node == n->id ? parse_external_out_port(r.port) : std::nullopt) outputs[output->first] = &r;
                }
                if (!outputs.empty()) inst.port_values.push_back({"external.out.count", ConstValue{false, outputs.size()}});
                std::size_t output_index = 0;
                for (const auto& [position, read] : outputs) {
                    const std::string port = "external.out." + std::to_string(output_index++);
                    inst.port_values.push_back({port + ".name", ConstValue{false, parse_external_out_port(read->port)->second}});
                    out.variable_port_edges.push_back({referent(read->variable), PortRef{id, port}});
                }
                break;
            }
            case NodeRole::PlayTimeline: {
                inst.type_class = "FLOW_SPAWNWAIT";
                u64 count = 0;
                for (const PlayLink& p : g.plays) {
                    if (p.from != n->id) continue;
                    inst.port_values.push_back({"spawn.node." + std::to_string(count), ConstValue{false, full_id(p.to).raw}});
                    inst.port_values.push_back({"spawn.skip." + std::to_string(count), ConstValue{false, p.skip_on_fast_forward ? 1u : 0u}});
                    ++count;
                }
                inst.port_values.insert(inst.port_values.begin(), {"spawn.count", ConstValue{false, count}});
                break;
            }
            default:
                inst.type_class = e.bind_class;
                inst.type_hash = e.typehash;
                for (const CatalogPort& p : e.ports) {
                    if (p.output || wire_input(n->id, p.name)) continue;
                    if (const auto from = n->literals.find(p.name + ".fparam"); from != n->literals.end()) {
                        const std::string t(1, input_param_char(p.type));
                        out.expression_roots.push_back({PortRef{id, p.name}, "op:" + t + ";fparam " + t + " " + std::to_string(from->second.bits)});
                    }
                }
                if (waits_for_delayinit(g, c, n->id)) {
                    inst.port_values.push_back({"delayinit", ConstValue{false, 1}});
                    if (n->delayinit_early) inst.port_values.push_back({"delayinit_early", ConstValue{false, 1}});
                }
                if (n->clip) {
                    set_clip_window(inst, *n->clip);
                    for (const ClipCurve& cv : n->clip->curves) {
                        TimelineCurve curve{0, 0, cv.lo, cv.hi, {}};
                        for (const CurveKey& k : cv.keys) curve.keys.push_back({k.frame, k.value, k.in_frame, k.in_value, k.out_frame, k.out_value});
                        out.expression_roots.push_back({PortRef{id, cv.port}, curve_body(curve)});
                    }
                }
                break;
        }
        if (const auto at = listen_at.find(n->id); at != listen_at.end()) {
            std::size_t slot = 0;
            bool lowered = true;
            for (const GraphNode* on : at->second) {
                lowered = lowered && lower_listeners(*on, inst, slot);
                slot += event_count(*on);
            }
            if (!lowered) continue;
        }
        if (const auto at = gated_at.find(n->id); at != gated_at.end()) {
            std::size_t slot = 0;
            const auto has_listener = [&](std::size_t k) {
                return std::any_of(inst.port_values.begin(), inst.port_values.end(),
                                   [&](const auto& p) { return p.first == listener_port(k, "event"); });
            };
            while (has_listener(slot)) ++slot;
            bool lowered = true;
            for (const auto& [on, exit] : at->second) {
                inst.port_values.push_back({listener_port(slot, "event"), ConstValue{false, on->exits[exit].name_hash}});
                inst.port_values.push_back({listener_port(slot, "limit"), ConstValue{false, listener_limit(*on, exit)}});
                if (listener_once(*on, exit)) inst.port_values.push_back({listener_port(slot, "once"), ConstValue{false, 1}});
                if (!lower_listen_filters(*on, inst, exit, slot)) {
                    lowered = false;
                    break;
                }
                if (const Feed gate = feed(on->id, "shouldexecute"); gate.node != nullptr || gate.read != nullptr) {
                    inst.port_values.push_back({listener_port(slot, "gate.by"), ConstValue{false, full_id(on->id).raw}});
                }
                ++slot;
            }
            if (!lowered) continue;
        }
        out.nodes.push_back(std::move(inst));

        for (const CatalogExit& x : node_exits(*n, e)) {
            const ExitPin pin{true, x.ordinal, true, x.name_hash};
            const GraphNode* leaves = n;   // the node whose exit this pin takes: past the call's stores, the last store's
            u32 leaves_by = x.ordinal;
            const auto exit_link = [&] {
                return std::find_if(g.links.begin(), g.links.end(), [&](const ExecLink& l) { return l.from == leaves->id && l.exit == leaves_by; });
            };
            auto link = exit_link();
            while (link != g.links.end() && call_stores.count(link->to)) {
                leaves = g.node(link->to);
                leaves_by = node_exits(*leaves, *c.find(leaves->type)).front().ordinal;
                link = exit_link();
            }
            if (link != g.links.end()) {
                out.execution_edges.push_back({id, pin, full_id(link->to), false});
                continue;
            }
            // stock gives an unrouted FLOW_EXIT no stub, nor a clip or a step a Play Timeline plays: its thread ends;
            // an End keeping stock's own pins (graph_import) routes them as any node does
            if ((e.role == NodeRole::End && n->exits.empty()) || n->clip || played.count(n->id)) continue;
            if (std::find(leaves->open_exits.begin(), leaves->open_exits.end(), leaves_by) != leaves->open_exits.end()) continue;
            const NodeId stub{(u64{1} << 32) | id.node_hash()};
            add_stub(stub);
            out.execution_edges.push_back({id, pin, stub, false});
        }

        if (e.role != NodeRole::Bind) continue;   // an intrinsic's literals are its parameters above
        for (const auto& [port, lit] : n->literals) {
            if (port.ends_with(".fparam") || port.ends_with(".accessor") || n->literals.contains(port + ".fparam")) continue;   // an operator root above
            const Feed f = feed(n->id, port);
            if ((f.node != nullptr || f.read != nullptr) && !text_port_wire_ignored(g, c, *n, port)) continue;
            if (const auto v = literal_value(lit)) out.literal_bindings.push_back({PortRef{id, port}, *v});
        }
        // An unset symbol is rad_hash("") == ~0, never 0: stock writes ~0 into every symbol port it
        // leaves unset (280 of 949 symbol literals in the regenerated stock bodies, none 0), and a
        // global send with actor/component 0 would name a target instead of broadcasting.
        for (const CatalogPort& p : e.ports) {
            if (p.output || p.type != PinType::Symbol || n->literals.contains(p.name) || n->literals.contains(p.name + ".fparam")) continue;
            const Feed f = feed(n->id, p.name);
            if (f.node != nullptr || f.read != nullptr) continue;
            out.literal_bindings.push_back({PortRef{id, p.name}, ConstValue{false, ~u64{0}}});
        }
    }
    for (const RawEdge& e : g.raw_edges) emit_raw_exit(e.t);
    if (!refused.empty()) return refused;
    for (NodeInstance& t : terminals) out.nodes.push_back(std::move(t));
    if (g.entry_order) {
        // Stock's entry order is kept: the entries take the slots they occupy, in the lifted sequence.
        std::map<u64, std::size_t> rank;
        for (std::size_t i = 0; i < g.entry_order->size(); ++i) rank.emplace((*g.entry_order)[i], i);
        std::vector<std::size_t> slots;
        std::vector<NodeInstance> entries;
        for (std::size_t i = 0; i < out.nodes.size(); ++i) {
            if (!rank.count(out.nodes[i].id.raw)) continue;
            slots.push_back(i);
            entries.push_back(std::move(out.nodes[i]));
        }
        std::stable_sort(entries.begin(), entries.end(),
                         [&](const NodeInstance& a, const NodeInstance& b) { return rank[a.id.raw] < rank[b.id.raw]; });
        for (std::size_t k = 0; k < slots.size(); ++k) out.nodes[slots[k]] = std::move(entries[k]);
    }
    for (const GraphAccessorOrder& a : g.accessor_orders) out.accessor_orders.push_back({full_id(a.node), a.ports});
    const bool imported = g.thread_count != 0 || g.entry_order;
    if (!imported || g.rewired || std::ranges::any_of(g.nodes, [&](const GraphNode& n) { return is_added(g, n.id); })) {
        for (const GraphNode& n : g.nodes) out.input_orders.push_back({full_id(n.id), input_order(g, c, n.id)});
    }
    // Each while keeps a counter in the thread data, so the sizing follows the loops the graph holds.
    out.thread_sizing.while_count = static_cast<u32>(std::count_if(
        out.nodes.begin(), out.nodes.end(), [](const NodeInstance& n) { return n.type_class == "FLOW_WHILE"; }));
    out.thread_sizing.for_count = static_cast<u32>(std::count_if(
        out.nodes.begin(), out.nodes.end(), [](const NodeInstance& n) { return n.type_class == "FLOW_FORLOOP"; }));
    out.save_counters = g.save_counters;
    for (const TraceCall& call : g.node_traces) {
        if (std::ranges::any_of(out.nodes, [&](const NodeInstance& n) { return n.id.raw == call.node; })) out.node_traces.push_back(call);
    }
    out.thread_sizing.thread_count = thread_count(g);
    if (out.thread_sizing.thread_count == g.thread_count) out.thread_sizing.thread_data_count = g.thread_data_count;
    for (const GraphFunction& f : g.functions) {
        FunctionDefinition d;
        d.name_hash = function_hash(f);
        const auto led_to = [&](u32 exit) {
            const auto link = std::find_if(g.links.begin(), g.links.end(), [&](const ExecLink& l) { return l.from == f.entry && l.exit == exit; });
            return f.entry != 0 && link != g.links.end() ? full_id(link->to) : NodeId{};
        };
        d.start_node = led_to(0);
        if (d.start_node.raw == 0 && f.entry != 0 && f.starts_at_end) d.start_node = NodeId{(u64{1} << 32) | full_id(f.entry).node_hash()};
        d.semaphore = f.semaphore;
        d.concurrency_k = f.concurrency;
        d.full_k = f.full_concurrency;
        if (d.full_k != 0) d.full_start = led_to(1);
        d.accepted.push_back(d.name_hash);
        d.accepted.insert(d.accepted.end(), f.aliases.begin(), f.aliases.end());
        d.display = f.name;
        for (const FunctionParamDecl& p : f.params) d.params.push_back({param_hash(p), lowered_kind(p.kind), p.actor_name});
        out.functions.push_back(std::move(d));
    }
    out.functions.insert(out.functions.end(), g.raw_functions.begin(), g.raw_functions.end());
    for (const GraphVariable& v : g.variables) {
        std::optional<ConstValue> initial;
        if (v.initial) initial = ConstValue{false, *v.initial};
        if (v.initial_text) {
            // allocate_graph copies the whole 64-byte member; the text's tail is zero
            std::vector<u8> bytes(kMaxVariableText + 1, 0);
            std::copy(v.initial_text->begin(), v.initial_text->end(), bytes.begin());
            initial = ConstValue{true, next_pool_key++};
            out.literal_pool.emplace(initial->bits, std::move(bytes));
        }
        if (v.initial_vector) {
            initial = ConstValue{true, next_pool_key++};
            out.literal_pool.emplace(initial->bits, *v.initial_vector);
        }
        out.variables.push_back({ReferentRef{ReferentClass::Variable, variable_member(v), lowered_kind(v.kind)}, initial, v.id_key});
    }
    out.variables.insert(out.variables.end(), g.raw_variables.begin(), g.raw_variables.end());
    const auto flags = static_cast<u64>(std::ranges::count_if(out.variables, [](const ScriptVariable& v) { return v.ref.var_kind == VarKind::Flag; }));
    for (NodeInstance& n : out.nodes) {
        if (n.type_class == "FLOW_SETBYNAME") n.port_values.push_back({"byname.count", ConstValue{false, flags}});
    }
    out.shipped_empty = g.nodes.empty() && g.entry_order && g.entry_order->empty() && g.functions.empty() && g.raw_functions.empty();
    if (Status st = validate(out, c.schema()); !st.ok()) return std::vector<Diagnostic>(st.diagnostics().begin(), st.diagnostics().end());
    return out;
}

namespace {

// A whole node id in the text: "0x4" must not match the start of "0x4e".
std::size_t find_node_id(std::string_view text, std::string_view id, std::size_t from = 0) {
    const auto part_of_id = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_'; };
    for (std::size_t at = text.find(id, from); at != std::string_view::npos; at = text.find(id, at + 1)) {
        const std::size_t end = at + id.size();
        if ((at == 0 || !part_of_id(text[at - 1])) && (end == text.size() || !part_of_id(text[end]))) return at;
    }
    return std::string_view::npos;
}

}  // namespace

u32 diagnostic_node(const AuthoredGraph& g, const Diagnostic& d) {
    for (const GraphNode& n : g.nodes) {
        if (d.subject == node_name(lowered_id(n)) || d.subject == node_name(NodeId{n.id})) return n.id;
    }
    // the node the message names first is the one it is about
    u32 first = 0;
    std::size_t first_at = std::string::npos;
    for (const GraphNode& n : g.nodes) {
        const std::size_t at = find_node_id(d.message, node_name(lowered_id(n)));
        if (at < first_at) {
            first = n.id;
            first_at = at;
        }
    }
    return first;
}

Diagnostic name_backend_refusal(const AuthoredGraph& g, const NodeCatalog& c, Diagnostic d) {
    const u32 node = detail::g_mutant_unnamed_backend_refusals ? 0 : diagnostic_node(g, d);
    if (node == 0) return d;
    if (find_node_id(d.message, node_name(lowered_id(*g.node(node)))) == std::string::npos) {
        d.message = node_label(g, c, node) + ": " + d.message;
    }
    // every node the message names, not only the one it is about
    for (const GraphNode& n : g.nodes) {
        const std::string id = node_name(lowered_id(n));
        const std::string label = node_label(g, c, n.id);
        for (std::size_t at = find_node_id(d.message, id); at != std::string::npos; at = find_node_id(d.message, id, at + label.size())) {
            d.message.replace(at, id.size(), label);
        }
    }
    d.message += " Change or delete that node in the graph, then build or export again.";
    d.subject = node_name(NodeId{node});
    return d;
}

namespace {

Result<GeneratedModule> generate_graph(const AuthoredGraph& g, const NodeCatalog& c, const model::Document& doc,
                                       std::string_view asset, const EventRegistry* events);

// The touch-all must-fail: every graph copied and every typed node given a new id.
AuthoredGraph reid_all(AuthoredGraph g) {
    for (GraphNode& n : g.nodes) {
        if (!n.raw && !n.lifted_id) n.lifted_id = NodeId{n.id ^ 0x40000000u};
    }
    return g;
}

void report_copies_as_units(GeneratedModule& m, const std::unordered_map<u32, u32>& origin) {
    const auto unit_of = [&](u32 id) {
        const auto it = origin.find(id);
        return it == origin.end() ? id : it->second;
    };
    for (FeatureUse& f : m.features) f.node = unit_of(f.node);
    for (auto& [node, hash] : m.fragment_hashes) node = unit_of(node);
    for (GeneratedModule::RootBody& r : m.root_bodies) r.node = unit_of(r.node);
    for (GeneratedModule::EntryFold& f : m.entry_folds) {
        f.on_event = unit_of(f.on_event);
        f.target = unit_of(f.target);
    }
    for (GeneratedModule::NodeShape& s : m.shapes) {
        if (s.node <= 0xffffffffu) s.node = unit_of(static_cast<u32>(s.node));
    }
}

// GOALFLASH-V3 §4.6: a level_light literal that no runtime light of the compiled document has does nothing in game:
// either no light has its id, or the light is baked only, which the game never adds (usage bit 0; target sets skip it
// too). It runs on the expanded graph; a bound port is filled by its set at expansion and a wired one at run time, so
// neither is checked. Copies of one authored node warn once per light.
void warn_lights_not_in_level(Result<GeneratedModule>& gen, const AuthoredGraph& checked, const AuthoredGraph& authored,
                              const std::unordered_map<u32, u32>& origin, const NodeCatalog& c, const model::Document& doc,
                              std::string_view asset) {
    if (!gen.has_value() || echo::perf::mutant("light_check_off")) return;
    std::optional<std::unordered_map<u64, const model::SceneLight*>> level_lights;
    std::set<std::tuple<u32, std::string, u64>> warned;
    for (const GraphNode& n : checked.nodes) {
        const auto unit = origin.find(n.id);
        const u32 authored_id = unit == origin.end() ? n.id : unit->second;
        for (const auto& [port, lit] : n.literals) {
            if (lit.type != PinType::Symbol || port_role(n.type, port) != PortRole::LevelLight) continue;
            if (bound_port_set(authored, authored_id, port) != nullptr) continue;
            const bool wired = std::any_of(checked.data.begin(), checked.data.end(), [&](const DataLink& l) { return l.to == n.id && l.in_port == port; }) ||
                               std::any_of(checked.reads.begin(), checked.reads.end(), [&](const VariableRead& r) { return r.node == n.id && r.port == port; });
            if (wired) continue;
            if (!level_lights) {
                level_lights.emplace();
                for (const model::SceneLight& light : doc.lights) level_lights->emplace(model::light_engine_id(light), &light);
            }
            const auto found = level_lights->find(lit.bits);
            const model::SceneLight* light = found == level_lights->end() ? nullptr : found->second;
            const bool baked_only = light != nullptr && model::use_of(*light) == model::LightUse::BakedOnly &&
                                    !echo::perf::mutant("light_baked_counts");
            if (light != nullptr && !baked_only) continue;
            if (!warned.emplace(authored_id, port, lit.bits).second && !echo::perf::mutant("light_warn_each_copy")) continue;
            const std::string where = std::string(asset) + ": node " + node_label(authored, c, authored_id);
            if (baked_only) {
                gen.add({Severity::Warning, "SCR.LIGHT.BAKED_ONLY",
                         where + ": " + light->name + " is baked only, so it can't change colour in game. Set the light to "
                                 "change in game too, or pick another light.",
                         std::string(asset), {}});
            } else {
                gen.add({Severity::Warning, "SCR.LIGHT.NOT_IN_LEVEL",
                         where + " sets a light this level doesn't have (deleted?); it will do nothing in game.", std::string(asset), {}});
            }
        }
    }
}

}  // namespace

Result<GeneratedModule> generate(const AuthoredGraph& g, const NodeCatalog& c, const model::Document& doc,
                                 std::string_view asset, const EventRegistry* events, const TargetSource* targets) {
    if (g.target_sets.empty() || detail::tset_disabled()) {
        Result<GeneratedModule> plain = detail::target_set_mutant() == detail::TargetSetMutant::ExpandTouchAll
                                            ? generate_graph(reid_all(g), c, doc, asset, events)
                                            : generate_graph(g, c, doc, asset, events);
        warn_lights_not_in_level(plain, g, g, {}, c, doc, asset);
        return plain;
    }
    std::unique_ptr<TargetSource> doc_source;
    if (targets == nullptr) {
        if (detail::target_set_mutant() == detail::TargetSetMutant::CheckNeedsSource) {
            return std::vector{*ship_source_refusal(g, nullptr, asset)};
        }
        doc_source = doc_target_source(doc);
        targets = doc_source.get();
    }
    std::vector<Diagnostic>      warnings;
    std::unordered_map<u32, u32> origin;
    Result<std::optional<AuthoredGraph>> expanded = expand_target_sets(g, doc, *targets, expand_rules(), warnings, &origin);
    if (!expanded.has_value()) return std::vector<Diagnostic>(expanded.diagnostics().begin(), expanded.diagnostics().end());
    const AuthoredGraph& built = expanded.value() ? *expanded.value() : g;
    Result<GeneratedModule> gen = generate_graph(built, c, doc, asset, events);
    if (!gen.has_value()) {
        std::vector<Diagnostic> named(gen.diagnostics().begin(), gen.diagnostics().end());
        for (Diagnostic& d : named) {
            const u32 node = diagnostic_node(built, d);
            if (const auto unit = origin.find(node); unit != origin.end()) d.subject = node_name(NodeId{unit->second});
        }
        return named;
    }
    report_copies_as_units(gen.value(), origin);
    for (Diagnostic& w : warnings) {
        w.subject = std::string(asset);
        gen.add(std::move(w));
    }
    if (echo::perf::mutant("light_check_unexpanded")) warn_lights_not_in_level(gen, g, AuthoredGraph{}, {}, c, doc, asset);
    else warn_lights_not_in_level(gen, built, g, origin, c, doc, asset);
    return gen;
}

namespace {

Result<GeneratedModule> generate_graph(const AuthoredGraph& g, const NodeCatalog& c, const model::Document& doc,
                                       std::string_view asset, const EventRegistry* events) {
    if (const auto game = without_server_inputs(g, c)) return generate_graph(*game, c, doc, asset, events);
    Result<ScriptGraph> lowered = lower(g, c, doc, asset);
    if (!lowered.has_value()) return std::vector<Diagnostic>(lowered.diagnostics().begin(), lowered.diagnostics().end());
    for (auto& named : project_event_names(events)) lowered.value().event_names.push_back(std::move(named));
    Result<GeneratedModule> gen = generate_cpp(lowered.value(), c.schema());
    if (gen.ok()) {
        std::map<u64, u32> typed_ids;   // lifted id -> editor id, for the nodes the features are keyed by
        for (const GraphNode& n : g.nodes) {
            if (!n.raw) typed_ids.emplace(lowered_id(n).raw, n.id);
        }
        for (const ExpressionRoot& r : lowered.value().expression_roots) {
            if (const auto editor = typed_ids.find(r.dst.node.raw); editor != typed_ids.end()) {
                gen.value().root_bodies.push_back({editor->second, r.dst.port, r.body});
            } else if (r.dst.node.raw <= 0xffffffffu) {
                gen.value().root_bodies.push_back({static_cast<u32>(r.dst.node.raw), r.dst.port, r.body});
            }
        }
        for (const auto& [on_event, target] : lowered.value().folded_listeners) gen.value().entry_folds.push_back({on_event, target});
        for (GeneratedModule::NodeShape& s : gen.value().shapes) {
            if (const auto editor = typed_ids.find(s.node); editor != typed_ids.end()) s.node = editor->second;
        }
        record_features(g, c, gen.value());
        return gen;
    }
    std::vector<Diagnostic> named;
    for (const Diagnostic& d : gen.diagnostics()) named.push_back(name_backend_refusal(g, c, d));
    if (named.empty()) named.push_back(blocking("SCR.GRAPH.CODEGEN", "Code generation produced nothing.", std::string(asset)));
    return named;
}

}  // namespace

std::shared_ptr<const AuthoredGraph> GraphStore::get(std::string_view name) const {
    const auto it = graphs_.find(name);
    return it == graphs_.end() ? nullptr : it->second;
}

void GraphStore::set(std::string_view name, std::shared_ptr<const AuthoredGraph> graph) {
    ++revision_;
    if (!graph) {
        if (const auto it = graphs_.find(name); it != graphs_.end()) graphs_.erase(it);
        return;
    }
    if (const auto marked = by_others_.find(name); marked != by_others_.end()) {
        marked->second.last = graph;
    } else {
        const auto same = std::ranges::find_if(by_others_, [&](const auto& row) { return row.second.last && *row.second.last == *graph; });
        if (same != by_others_.end()) by_others_.emplace(name, ByOthers{graph, same->second.sha256});
    }
    graphs_.insert_or_assign(std::string(name), std::move(graph));
}

void GraphStore::mark_by_others(std::string_view name, std::string sha256) {
    const std::shared_ptr<const AuthoredGraph> graph = get(name);
    if (graph && *graph != AuthoredGraph{}) by_others_.insert_or_assign(std::string(name), ByOthers{graph, std::move(sha256)});
}

static std::string game_script_row(u64 asset) { return "game:" + std::to_string(asset); }

void GraphStore::mark_game_script_by_others(u64 asset, std::string sha256) {
    by_others_.insert_or_assign(game_script_row(asset), ByOthers{nullptr, std::move(sha256)});
}

bool GraphStore::game_script_by_others(u64 asset) const { return !by_others_.empty() && by_others_.contains(game_script_row(asset)); }

std::size_t GraphStore::count_by_others() const {
    return static_cast<std::size_t>(std::ranges::count_if(by_others_, [&](const auto& row) { return graphs_.contains(row.first); }));
}

std::vector<std::string> GraphStore::allow_by_others() {
    std::vector<std::string> came_as;
    for (auto& [name, row] : by_others_) came_as.push_back(std::move(row.sha256));
    by_others_.clear();
    return came_as;
}

std::vector<std::string> GraphStore::names() const {
    std::vector<std::string> out;
    for (const auto& kv : graphs_) out.push_back(kv.first);
    return out;
}

void GraphStore::clear() {
    graphs_.clear();
    by_others_.clear();
    ++revision_;
}

GraphEditCommand::GraphEditCommand(std::shared_ptr<GraphStore> store, std::string graph,
                                   std::shared_ptr<const AuthoredGraph> before,
                                   std::shared_ptr<const AuthoredGraph> after, std::string label, CommandId coalesce)
    : store_(std::move(store)), graph_(std::move(graph)), before_(std::move(before)), after_(std::move(after)),
      label_(std::move(label)), coalesce_(coalesce) {}

void GraphEditCommand::apply(model::DocumentEditor&) { store_->set(graph_, after_); }
void GraphEditCommand::revert(model::DocumentEditor&) { store_->set(graph_, before_); }

std::size_t GraphEditCommand::approx_bytes() const {
    const auto size = [](const std::shared_ptr<const AuthoredGraph>& g) {
        return g ? g->nodes.size() * sizeof(GraphNode) + g->links.size() * sizeof(ExecLink) +
                       g->comments.size() * sizeof(GraphComment) + g->reroutes.size() * sizeof(GraphReroute)
                 : 0;
    };
    return sizeof(*this) + size(before_) + size(after_);
}

namespace {

const codecs::CrEmitter* script_emitter() {
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == "CScriptCRWin10") return &e;
    }
    return nullptr;
}

std::optional<FieldId> field_id(const codecs::CrEmitter& emitter, std::string_view name,
                                std::span<const std::pair<FieldId, model::FieldValue>> defaults) {
    Result<model::FieldRef> ref = model::FieldAccess::resolve(emitter.system, name);
    if (!ref.has_value()) return std::nullopt;
    for (const auto& field : defaults) {
        model::ComponentInstance probe;
        probe.fields.push_back(field);
        if (model::FieldAccess::read(probe, ref.value()) != nullptr) return field.first;
    }
    return std::nullopt;
}

model::FieldValue u32_field(u32 v) {
    model::FieldValue f;
    f.kind = registry::ValueKind::U32;
    f.v = v;
    return f;
}

u32 slot_of(const model::ComponentInstance& c) {
    for (const auto& [id, value] : c.fields) {
        if (id == codecs::slot_field()) {
            if (const u32* p = std::get_if<u32>(&value.v)) return *p;
        }
    }
    return 0;
}

struct Row {
    const model::Actor*             actor;
    const model::ComponentInstance* component;
};

// Every row of `system` in the order the assembler writes them.
std::vector<Row> rows_of(const model::Document& doc, CsNameHash system) {
    std::vector<Row> rows;
    for (const model::Actor* a : model::actors_in_canonical_order(doc)) {
        for (const model::ComponentInstance* c : model::components_in_canonical_order(*a)) {
            if (c->system == system) rows.push_back({a, c});
        }
    }
    return rows;
}

std::vector<codecs::TableRow> table_rows(std::span<const Row> rows) {
    std::vector<codecs::TableRow> out;
    out.reserve(rows.size());
    for (const Row& r : rows) out.push_back({r.actor->id, slot_of(*r.component)});
    return out;
}

// The rows whose slot `slots` (from grouped_slots, live rows first) changes.
std::vector<ScriptAttachCommand::SlotChange> moved_rows(std::span<const Row> rows, std::span<const u32> slots) {
    std::vector<ScriptAttachCommand::SlotChange> out;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const u32 slot = slot_of(*rows[i].component);
        if (slots[i] != slot) out.push_back({rows[i].actor->id, rows[i].component->instance_name, slot, slots[i]});
    }
    return out;
}

}  // namespace

Result<CsNameHash> script_component_system() {
    const codecs::CrEmitter* e = script_emitter();
    if (e == nullptr) {
        return std::vector{blocking("SCR.ATTACH.NO_SCRIPT_TABLE",
                                    "This build does not know the game's script component table (CScriptCRWin10).")};
    }
    return e->system;
}

Result<keys::MapScopedKey> script_asset_key(std::string_view map, std::string_view graph) {
    return keys::map_scoped(map, graph);
}

Symbol64 script_component_name(std::string_view graph) { return rad_hash("script_" + std::string(graph)); }

Symbol64 graph_component_name(std::string_view graph, const AuthoredGraph& g) {
    return g.instance.empty() ? script_component_name(graph) : rad_hash(g.instance);
}

std::size_t reenable_graph_rows(model::Document& doc, const GraphStore& graphs) {
    constexpr FieldId kComponentFlags{19};
    constexpr u32     kDisableComponentOnInit = 1;
    const Result<CsNameHash> system = script_component_system();
    if (!system.has_value()) return 0;
    std::set<Symbol64> graph_rows;
    for (const std::string& name : graphs.names()) {
        if (const std::shared_ptr<const AuthoredGraph> g = graphs.get(name)) graph_rows.insert(graph_component_name(name, *g));
    }
    std::size_t fixed = 0;
    for (model::Actor& actor : doc.actors) {
        for (model::ComponentInstance& comp : actor.components) {
            if (comp.system != system.value() || !graph_rows.contains(comp.instance_name)) continue;
            for (auto& [id, value] : comp.fields) {
                u32* flags = id == kComponentFlags ? std::get_if<u32>(&value.v) : nullptr;
                if (flags == nullptr || (*flags & kDisableComponentOnInit) == 0) continue;
                *flags &= ~kDisableComponentOnInit;
                ++fixed;
            }
        }
    }
    return fixed;
}

std::vector<ActorId> split_script_hosts(const model::Document& doc) {
    std::vector<ActorId> split;
    const Result<CsNameHash> system = script_component_system();
    if (!system.has_value()) return split;
    for (const model::Actor& a : doc.actors) {
        std::vector<u32> slots;
        for (const model::ComponentInstance& c : a.components) {
            if (c.system == system.value()) slots.push_back(slot_of(c));
        }
        if (slots.size() < 2) continue;
        const auto [lo, hi] = std::ranges::minmax(slots);
        if (hi - lo + 1 != slots.size()) split.push_back(a.id);
    }
    return split;
}

std::optional<ActorId> level_script_owner(const model::Document& doc) {
    if (const Result<CsNameHash> system = script_component_system(); system.has_value()) {
        const auto has_space = [](const model::Actor& a, auto&& wanted) {
            return std::ranges::any_of(a.components, [&](const model::ComponentInstance& c) {
                const codecs::ComponentSpaceKey* key = codecs::component_space_key(c.system);
                return key != nullptr && wanted(std::string_view(key->cs_name));
            });
        };
        const auto placed = [&](const model::Actor& a) { return has_space(a, [](std::string_view n) { return n == "ncaTransform"; }); };
        const auto networked = [&](const model::Actor& a) { return has_space(a, [](std::string_view n) { return n == "R15NetId"; }); };
        const auto ui_or_pooled = [&](const model::Actor& a) {
            return has_space(a, [](std::string_view n) { return n.starts_with("R15UIPage") || n == "R15NetPooledActor"; });
        };
        // The networked game-mode actor (no transform, R15NetId; not a UI page or a pooled actor)
        // is the one whose scripts ticked in L7 (V_RULES). Among several (arena has two), and in
        // each fallback, the most script rows wins, then the latest last row, which renumbers the
        // fewest rows on attach. The project pins the pick (EditorSession::level_script_host).
        struct Pick {
            std::optional<ActorId> actor;
            std::size_t            rows{};
            u32                    last{};
            void offer(const model::Actor& a, std::size_t n, u32 last_slot) {
                if (n == 0 && actor) return;
                if (!actor || n > rows || (n == rows && last_slot > last)) {
                    actor = a.id;
                    rows = n;
                    last = last_slot;
                }
            }
        };
        Pick game_mode, busiest_logic, busiest;
        for (const model::Actor* a : model::actors_in_canonical_order(doc)) {
            std::size_t rows = 0;
            u32 last = 0;
            for (const model::ComponentInstance& c : a->components) {
                if (c.system != system.value()) continue;
                ++rows;
                last = std::max(last, slot_of(c));
            }
            if (rows == 0 && !networked(*a)) continue;
            if (rows > 0) busiest.offer(*a, rows, last);
            if (placed(*a) || ui_or_pooled(*a)) continue;
            if (networked(*a)) game_mode.offer(*a, rows, last);
            if (rows > 0) busiest_logic.offer(*a, rows, last);
        }
        if (game_mode.actor) return game_mode.actor;
        if (busiest_logic.actor) return busiest_logic.actor;
        if (busiest.actor) return busiest.actor;
    }
    return level_root(doc);
}

std::optional<ActorId> level_root(const model::Document& doc) {
    std::unordered_map<ActorId, std::size_t> index;
    for (std::size_t i = 0; i < doc.actors.size(); ++i) index.emplace(doc.actors[i].id, i);
    constexpr std::size_t kUnknown = SIZE_MAX;
    std::vector<std::size_t> root(doc.actors.size(), kUnknown);
    std::vector<std::size_t> size(doc.actors.size(), 0);
    std::vector<std::size_t> chain;
    for (std::size_t i = 0; i < doc.actors.size(); ++i) {
        std::size_t at = i;
        chain.clear();
        // A cycle or a dangling parent ends the walk at the last actor reached.
        while (root[at] == kUnknown && std::find(chain.begin(), chain.end(), at) == chain.end()) {
            chain.push_back(at);
            const std::optional<ActorId>& parent = doc.actors[at].parent;
            const auto next = parent ? index.find(*parent) : index.end();
            if (next == index.end()) break;
            at = next->second;
        }
        const std::size_t r = root[at] != kUnknown ? root[at] : at;
        for (const std::size_t c : chain) root[c] = r;
        ++size[r];
    }
    std::optional<ActorId> best;
    std::size_t best_size = 0;
    for (std::size_t i = 0; i < doc.actors.size(); ++i) {
        if (!doc.actors[i].parent && size[i] > best_size) {
            best = doc.actors[i].id;
            best_size = size[i];
        }
    }
    return best;
}

using TablePatches = Result<std::vector<model::BodyPatch>>;

// What a level without a CScriptCR table needs before its first script row: the table's descriptor
// state and the component-space key without which the engine never creates the system.
TablePatches script_table_patches(const model::Document& doc, const codecs::CrEmitter& emitter) {
    const auto state_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(emitter.type_name)));
    const bool has_table = std::any_of(doc.resources.begin(), doc.resources.end(), [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Opaque && r.name == state_name;
    });
    if (has_table) return TablePatches(std::vector<model::BodyPatch>{});
    const codecs::ComponentSpaceKey* key = codecs::component_space_key(emitter.system);
    if (key == nullptr) {
        return TablePatches(std::vector{blocking("SCR.ATTACH.NO_SPACE_KEY",
            "Scripts cannot attach here: this level has no script table yet, and this editor build's component-space "
            "key list has no entry for CScriptCRWin10, so it cannot add one. Reinstall or rebuild the editor.")});
    }
    Result<codecs::CrTable> table = codecs::empty_cr_table(emitter);
    if (!table.has_value()) {
        return TablePatches(std::vector{blocking("SCR.ATTACH.NO_LAYOUT",
            "Scripts cannot attach here: this level has no script table yet, and this editor build has no record "
            "layout for CScriptCRWin10, so it cannot add one. Reinstall or rebuild the editor.")});
    }
    Result<std::optional<model::BodyPatch>> space = codecs::space_patch(doc, std::span<const u64>(&key->key, 1), {});
    if (!space.has_value()) return TablePatches(std::vector<Diagnostic>(space.diagnostics().begin(), space.diagnostics().end()));
    std::vector<model::BodyPatch> patches;
    model::BodyPatch create;
    create.kind = model::ResourceKind::Opaque;
    create.name = state_name;
    create.after = codecs::table_meta_to_body(emitter, table.value());
    create.creates = true;
    patches.push_back(std::move(create));
    if (space.value()) patches.push_back(std::move(*space.value()));
    return TablePatches(std::move(patches));
}

std::string attach_unavailable(const model::Document& doc) {
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) return {};   // make() reports the missing system itself
    const TablePatches patches = script_table_patches(doc, *emitter);
    return patches.has_value() ? std::string() : patches.diagnostics().front().message;
}

Result<std::unique_ptr<ScriptAttachCommand>> ScriptAttachCommand::make(const model::Document& doc, ActorId actor,
                                                                        Direction direction, std::string_view map,
                                                                        std::string_view graph, std::string_view instance) {
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) return std::vector<Diagnostic>(script_component_system().diagnostics().begin(),
                                                            script_component_system().diagnostics().end());
    Result<keys::MapScopedKey> key = script_asset_key(map, graph);
    if (!key.has_value()) return std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end());
    const model::Actor* owner = model::find_actor(doc, actor);
    if (owner == nullptr) return std::vector{blocking("SCR.ATTACH.NO_ACTOR", "Select an object to attach the script to.")};

    auto cmd = std::unique_ptr<ScriptAttachCommand>(new ScriptAttachCommand());
    cmd->direction_ = direction;
    cmd->actor_ = actor;
    cmd->system_ = emitter->system;
    cmd->instance_ = instance.empty() ? script_component_name(graph) : rad_hash(instance);
    const std::string who = owner->name.empty() ? "the object" : "'" + persistence::shown_actor_name(owner->name) + "'";
    cmd->label_ = std::string(direction == Direction::Attach ? "Attach script " : "Detach script ") + std::string(graph);

    const model::ComponentInstance* existing = model::find_component(*owner, emitter->system, cmd->instance_);
    const std::vector<Row> rows = rows_of(doc, emitter->system);

    if (direction == Direction::Attach) {
        TablePatches table = script_table_patches(doc, *emitter);
        if (!table.has_value()) return std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end());
        cmd->table_patches_ = std::move(table.value());
        if (existing != nullptr) {
            return std::vector{blocking("SCR.ATTACH.ALREADY", "'" + std::string(graph) + "' is already attached to " + who + ".")};
        }
        const auto defaults = codecs::default_record_fields(*emitter);
        // Flags stay zero, as on the stock rows that run from load. They are per row, not per table:
        // social's first row carries DisableComponentOnInit, and a graph that copied it never started.
        std::map<FieldId, model::FieldValue> fields(defaults.begin(), defaults.end());
        const auto set_named = [&](const char* name, model::FieldValue v) -> bool {
            const auto id = field_id(*emitter, name, defaults);
            if (id) fields[*id] = std::move(v);
            return id.has_value();
        };
        set_named("actorid", u32_field(0xFFFFu));
        set_named("numpooled", u32_field(0xFFFFu));
        model::FieldValue asset;
        asset.kind = registry::ValueKind::U64;
        asset.v = static_cast<u64>(key.value().hash);
        if (!set_named("scriptasset", asset)) {
            return std::vector{blocking("SCR.ATTACH.NO_ASSET_FIELD", "The script component table has no 'scriptasset' field.")};
        }
        fields[codecs::bitmap_bit_field()] = u32_field(0);

        fields[codecs::slot_field()] = u32_field(0);
        cmd->fields_.assign(fields.begin(), fields.end());
        cmd->plan_insert(doc);
    } else {
        if (existing == nullptr) {
            return std::vector{blocking("SCR.ATTACH.NOT_ATTACHED", "'" + std::string(graph) + "' is not attached to " + who + ".")};
        }
        cmd->fields_ = existing->fields;
    }
    return cmd;
}

void ScriptAttachCommand::insert(model::DocumentEditor& ed) {
    ed.create_component(actor_, system_, instance_);
    for (const auto& [id, value] : fields_) ed.set_field(actor_, system_, instance_, id, value);
}

void ScriptAttachCommand::erase(model::DocumentEditor& ed) { ed.remove_component(actor_, system_, instance_); }

void ScriptAttachCommand::slots(model::DocumentEditor& ed, bool forward) {
    for (const SlotChange& s : slot_changes_) {
        ed.set_field(s.actor, system_, s.instance, codecs::slot_field(), u32_field(forward ? s.after : s.before));
    }
}

// Slots are a dense set over the table in archive order, not canonical order. The new row asks
// for the end and joins its actor's run (grouped_slots), so every actor's rows stay adjacent.
void ScriptAttachCommand::plan_insert(const model::Document& doc) {
    const std::vector<Row> rows = rows_of(doc, system_);
    const codecs::TableRow entering{actor_, static_cast<u32>(rows.size())};
    const std::vector<u32> slots = codecs::grouped_slots(table_rows(rows), {&entering, 1});
    slot_changes_ = moved_rows(rows, slots);
    for (auto& [id, value] : fields_) {
        if (id == codecs::slot_field()) value = u32_field(slots.back());
    }
}

void ScriptAttachCommand::apply(model::DocumentEditor& ed) {
    if (direction_ == Direction::Attach) {
        // Planned against the table as it stands now: in a compound that first takes rows out (a
        // stock script replaced by this graph), make() saw the table before they left.
        const model::Document& doc = model::CommandStack::document_of(ed);
        for (const model::BodyPatch& p : table_patches_) model::write_body_patch(ed, doc, p, true);
        plan_insert(doc);
        slots(ed, true);
        insert(ed);
    } else {
        // Planned as it stands now too: a detach before this one in the same compound took a row out and moved others.
        const model::Document& doc = model::CommandStack::document_of(ed);
        fields_ = model::find_component(*model::find_actor(doc, actor_), system_, instance_)->fields;
        erase(ed);
        const std::vector<Row> staying = rows_of(doc, system_);
        slot_changes_ = moved_rows(staying, codecs::grouped_slots(table_rows(staying), {}));
        slots(ed, true);
    }
}

void ScriptAttachCommand::revert(model::DocumentEditor& ed) {
    if (direction_ == Direction::Attach) {
        erase(ed);
        slots(ed, false);
        for (auto p = table_patches_.rbegin(); p != table_patches_.rend(); ++p) model::write_body_patch(ed, model::CommandStack::document_of(ed), *p, false);
    } else {
        slots(ed, false);
        insert(ed);
    }
}

std::size_t ScriptAttachCommand::approx_bytes() const {
    return sizeof(*this) + fields_.size() * sizeof(fields_[0]) + slot_changes_.size() * sizeof(SlotChange);
}

std::vector<Attached> attached_scripts(const model::Document& doc, const GraphStore& store, std::string_view map) {
    std::vector<Attached> out;
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) return out;
    std::unordered_map<u64, std::string> by_asset;
    for (const std::string& name : store.names()) {
        if (Result<keys::MapScopedKey> key = keys::map_scoped(map, name); key.has_value()) {
            by_asset.emplace(static_cast<u64>(key.value().hash), name);
        }
    }
    Result<model::FieldRef> ref = model::FieldAccess::resolve(emitter->system, "scriptasset");
    if (!ref.has_value()) return out;
    for (const Row& r : rows_of(doc, emitter->system)) {
        const model::FieldValue* v = model::FieldAccess::read(*r.component, ref.value());
        const u64* asset = v ? std::get_if<u64>(&v->v) : nullptr;
        if (asset == nullptr) continue;
        Attached a{r.actor->id, r.component->instance_name, *asset, std::nullopt};
        if (const auto it = by_asset.find(*asset); it != by_asset.end()) a.graph = it->second;
        out.push_back(std::move(a));
    }
    return out;
}

Edit rename_sound_references(const AuthoredGraph& g, const NodeCatalog& c, const std::unordered_map<u32, u32>& events, std::size_t& renamed) {
    renamed = 0;
    const auto remapped = [&](u64 bits) -> std::optional<u64> {
        const auto to = events.find(static_cast<u32>(bits));
        if (to == events.end()) return std::nullopt;
        return (bits & ~u64{0xFFFFFFFFu}) | to->second;
    };
    AuthoredGraph out = g;
    for (const GraphNode& n : g.nodes) {
        for (const auto& [port, literal] : n.literals) {
            if (literal.type != PinType::SoundSymbol) continue;
            const std::optional<u64> bits = remapped(literal.bits);
            if (!bits) continue;
            Literal value = literal;
            value.bits = *bits;
            Edit step = set_literal(out, c, n.id, port, std::move(value));
            if (!step.graph) return step;
            out = std::move(*step.graph);
            ++renamed;
        }
    }
    for (GraphVariable& v : out.variables) {
        if (v.kind != VarKind::SoundSymbol || !v.initial) continue;
        if (const std::optional<u64> bits = remapped(*v.initial)) {
            v.initial = *bits;
            ++renamed;
        }
    }
    return accept(std::move(out));
}

}  // namespace echo::script
