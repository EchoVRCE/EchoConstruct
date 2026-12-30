#pragma once

// A script as a program file for the player's script host (docs/formats/client_script.md). It is made from the text
// generate_cpp writes, the same text the compiled way builds, so both ways do the same things in the same order. A
// statement this file has no instruction for is a refusal, never a guess.

#include <echo/scripting/graph_commands.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

// Operands of an instruction, one letter each:
//   v value  k ask  V variable  p part  C value block  F function  A parameter  T game step  E game expression
//   L listener  W watch  U curve  S step  t text  n port name (hash)  h hash or 64-bit number  P exit (hash)
//   i 32 bits  B one byte  b bytes (a length byte, then the bytes)
struct ClientOp {
    std::string_view name;
    char             result;   // type of the value it makes: f i b q s a 2 3 4 e; '?' by its operands; '-' none; 'k' an ask
    std::string_view operands;
    char             where;    // 'v' value blocks, 's' steps, '*' both
};
std::span<const ClientOp> client_ops();

inline constexpr u8  kWholePart = 0xff;
inline constexpr u16 kNoStep = 0xffff;

struct ClientInstruction {
    u8               op{};
    std::vector<u64> args;    // in the operands' order, without `b`
    std::string      bytes;   // the `b` operand
    bool operator==(const ClientInstruction&) const = default;
};
using ClientCode = std::vector<ClientInstruction>;

struct ClientProgram {
    // The game asks for an input by name and type and gets `width` bytes. Types: 0 int, 1 real, 2 symbol, 3 sound symbol,
    // 4 flag, 5 text pointer, 6 text, 7 object.
    struct Input {
        u64 name{};
        u8  type{}, width{};
        bool operator==(const Input&) const = default;
    };
    struct ExpressionType {
        u64                hash{};
        std::vector<Input> inputs;
        bool operator==(const ExpressionType&) const = default;
    };
    struct Variable {
        u8          kind{};
        u64         name{};
        bool        has_id{};
        u64         id{};
        std::string initial;   // empty: the kind's own start value
        bool operator==(const Variable&) const = default;
    };
    struct Param {
        u8   kind{};
        u64  name{};
        bool actor_name{};
        bool operator==(const Param&) const = default;
    };
    struct Function {
        std::vector<u64>   names;     // its own first, then every other name it answers to
        std::string        display;   // for the game's log
        std::vector<Param> params;
        u32                running{}, full_running{};
        u64                start{}, full_start{};   // steps or kNoStep; full_start counts when full_running is not 0
        bool operator==(const Function&) const = default;
    };
    struct Exit {
        u64 from{}, pin{}, to{};   // steps by number
        bool operator==(const Exit&) const = default;
    };
    struct Step {
        u64        id{};
        ClientCode code;
        bool operator==(const Step&) const = default;
    };
    struct Clip {
        u64 step{};
        i64 start_us{}, end_us{}, length_us{};
        bool operator==(const Clip&) const = default;
    };
    enum class Match : u8 { Any, Constant, Variable, Value };
    struct Condition {
        Match kind{};
        u64   of{};
        bool operator==(const Condition&) const = default;
    };
    struct Listener {
        u64       event{};
        u32       limit{};
        u64       step{};
        bool      direct{};   // only `send.one` starts it
        bool      once{};     // a thread that ends doesn't make room for another
        Condition actor, component, gate;
        bool operator==(const Listener&) const = default;
    };
    struct Wait {
        u64       event{}, step{};
        Condition actor;
        bool operator==(const Wait&) const = default;
    };
    struct Watch {
        u64  variable{}, step{};
        u32  limit{};
        bool from_outside{};   // the game's own writes start it too
        bool operator==(const Watch&) const = default;
    };
    struct SavedCounter {
        enum class Of : u8 { Nothing, Listener, Watch } of{};
        u64 index{};
        enum class In : u8 { Events, EventGroups, VariableGroups } in{};
        u64 group{}, key{};
        bool operator==(const SavedCounter&) const = default;
    };
    enum class When : u8 { Initialize, Autorun, Run, Checkpoint };
    struct Entry {
        When when{};
        u64  checkpoint{}, step{};
        bool operator==(const Entry&) const = default;
    };
    struct NameList {
        u64                      type{};
        std::vector<std::string> names;
        bool operator==(const NameList&) const = default;
    };
    struct Curve {
        u32              fps{}, start{}, end{};   // bits of floats, as the keys
        std::vector<u32> keys;                    // six per key
        bool operator==(const Curve&) const = default;
    };

    u32                       threads{}, thread_data{};
    std::vector<u64>          step_types;
    std::vector<ExpressionType> expression_types;
    std::vector<std::string>  texts;
    std::vector<NameList>     name_lists;
    std::vector<Variable>     variables;
    std::vector<Function>     functions;
    std::vector<Curve>        curves;
    std::vector<ClientCode>   values;
    std::vector<Step>         steps;   // ascending by id
    std::vector<Exit>         exits;   // ascending by step, then pin
    std::vector<Clip>         clips;
    std::vector<Entry>        entries;
    std::vector<Listener>     listeners;
    std::vector<Wait>         waits;
    std::vector<Watch>        watches;
    std::vector<SavedCounter> saved;
    bool operator==(const ClientProgram&) const = default;
};

// The kinds of variables and parameters, by the number the file gives them.
struct ClientKind {
    std::string_view name;
    u32              size, align;
    char             type;   // a value's type letter
};
std::span<const ClientKind> client_kinds();

// `cpp` is GeneratedModule::cpp.
Result<ClientProgram>    client_program(std::string_view cpp);
// Whether the generated function with this first line is the host's own part, which the exporter doesn't read.
bool                     client_host_part(std::string_view head);
Result<std::string>      write_client_program(ClientProgram);
// What the map's export calls: the bytes of overlay/scripts/<asset>.ecsp, or why not, naming the step in the graph. A graph
// with target sets is the expanded one's module; a step without a place in `graph` keeps its number.
Result<std::string>      client_script_file(const GeneratedModule&, const AuthoredGraph&, const NodeCatalog&);
// The strict reader the tests use; the player's checker has its own.
Result<ClientProgram>    read_client_program(std::string_view bytes);

}  // namespace echo::script
