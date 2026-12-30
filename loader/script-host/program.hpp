// A script the host can run: a checked program with every name, place and size already worked out.
#pragma once

#include "game_abi.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace script_host {

// A value of a block lies in the block's frame, at a multiple of 8 bytes. Values under 8 bytes are zero-extended.
enum class Code : u8 {
    Const, LoadVariable, LoadParameter, LoadText,
    GameTime, GameDelta, GameSeed, GameClosing, ThreadStart, ThreadSpawn, ThreadTimeline, ThreadEnd, ThreadActor, ThreadLoop,
    AddF, SubF, MulF, DivF, DivZeroF, RoundF, PowF, LerpF, SinF, InvSqrtF, AcosF, AtanF, MinF, MaxF, AbsF, NegF, GtF, GeF, NeF, UnorderedF, EqUnorderedF,
    Not, Select, BoolToInt,
    AddI, SubI, MulI, AndI, OrI, XorI, ShlI, ShrI, SarI, MulHighI, DivI, RemI, EqI, NeI, UgtI, UgeI, UltI, UleI, GtI, GeI, LtI, LeI,
    IntToF, UnsignedToF, FToInt, LongToF, LongLow, SubQ, EqQ, NeQ,
    ActorSpace, ActorIndex, ActorIndexHigh, ActorGeneration, ActorName, ActorJoin, ActorNamed,
    TextFirst, TextJoin, TextCompare, TextCompareNoCase, TextLength, TextPart, TextUpper,
    Vec2, Vec3, Vec4, Asset, Lane, IntToLong,
    Clear, Fill, AskRun, Out, Return, Trace,
    CallValue, Curve, Delay, FillBuffer, RunStep, RunClip,
    StoreVariable, StoreParameter, StoreText, StoreName, FlagByName, Watch,
    Leave, LeavePast, LeaveEnding, Pick, HoldUntil, WaitEvent, Switch, Random, Toggle, Limit, Shuffle, Join,
    Fork, While, WhileIf, For, RepeatBegin, Repeat, RepeatEver, Spawn,
    Send, SendOne, CallFunction, StoreArgument, StoreArgumentText, CallRun, LoadResult, LoadResultText,
    ExternalBegin, External, ExternalArgument, ExternalRun, ExternalResult, ExternalEnd, Missing,
};

struct Op {
    Code code;
    u8   size;
    u16  dst, a, b, c, d;   // values, in 8-byte units of the frame
    u32  x;                 // a place in the script's data, or a number in one of the program's lists
};
static_assert(sizeof(Op) == 16);

struct Block {
    std::vector<Op> ops;
    u32             frame = 0;    // bytes
    u16             result = 0;   // where the result lies in the frame
    u8              result_size = 0;
    char            result_type = 0;
};

struct Port { u64 type; const char* name; int value_type; bool expression, output, present; int offset; SetFn set; };

// One input of an asked expression: bytes that never change, or a place in the frame.
struct Input { u64 name; const u8* fixed; u32 at; u8 value_type, width; };
// What the step list demands of a value (client_script_guard), looked at when the step or the expression runs.
// What a guard looks for, after the file's own kinds 1 to 6.
enum : u8 { kTextGuard = 7, kCountGuard = 8, kLinkGuard = 9, kPlaceGuard = 10, kFlagGuard = 100 };

struct GuardCheck { u32 at; const u8* text; u8 what, size; bool real; double low, high; u32 count; };   // text: a buffer, instead of a place in the frame; count: the expression a kCountGuard asks, or the question in `asks` for a kPlaceGuard
struct Ask { u32 function, out, limit; std::vector<Input> inputs; std::vector<GuardCheck> guards; };
struct Push { u32 port; const u8* fixed; u32 at; };
struct StepRun { u32 function, limit; std::vector<Push> pushes; std::vector<GuardCheck> guards; };
struct TypeLimit { u32 per_frame, per_script; };   // 0: none
inline constexpr u32 kNoLimit = ~0u;
inline constexpr std::size_t kTraceValues = 8;
struct TraceCall { int level; const char* text; std::vector<std::pair<u16, char>> values; };

enum class Match : u8 { Any, Constant, Variable, Value };
struct Condition { Match kind; u64 of; };   // a constant, a place in the data, or a block

struct Listener { u64 event; i64 step; int limit; u32 counter; bool direct, once; Condition actor, component, gate; };
struct Wait { u64 event; i64 step; u32 counter; Condition actor; };
struct Watch { i64 step; int limit; u32 counter, variable; bool from_outside; };
struct Exit { u64 pin; i64 to; u32 to_step; };
struct Clip { i64 start, end, length; };
struct SpawnRow { i64 step; bool skipped, clip; };
struct Curve { float fps, start, end; std::vector<float> keys; };
struct ShuffledStep { u64 step; int count; u32 index, state, order; };
struct Counter { u64 key; u32 at; };
struct CounterGroup { u64 group; std::vector<Counter> counters; };

enum KindNumber : u8 { kFlag, kInt, kReal, kSymbol, kSoundSymbol, kString, kActor, kReal2, kReal3, kReal4, kRotation, kAsset, kKindCount };
struct Kind { u64 type; u8 size, align; };
inline constexpr Kind kKinds[kKindCount] = {
    {0xC8C33E483C7F1FB7ull, 1, 1},  {0xC8E8D0B1A899ECFEull, 4, 4},  {0xC8C33E4828761FBCull, 4, 4},  {0x41D2D42417210812ull, 8, 8},
    {0xC9B9CF7ABAD53918ull, 4, 4},  {0x41D2D429082A0919ull, 64, 1}, {0xE32DC7DBDA9B4BA2ull, 24, 8}, {0xE32DC7C8DC8E48E2ull, 8, 4},
    {0xE32DC7C8DC8E48E3ull, 12, 4}, {0xE32DC7C8DC8E48E4ull, 16, 4}, {0x24E280163DF68B68ull, 16, 4}, {0x1EF60D6CAA3AE73Aull, 32, 8},
};
inline constexpr char kKindTypes[] = "bifqisa2344e";   // the letter of each kind's values
inline constexpr u64 kActorNameType = 0xE0B944DDE1E8C893ull;

struct Variable { u8 kind; bool has_id; u32 at; u64 name, id; };
struct Parameter { u8 kind; u32 at; u64 name, type; };
struct Function {
    std::vector<u64>       names;
    std::string            display;   // its name for the game's log
    std::vector<Parameter> params;
    u32                    block = 0;   // bytes of its parameters
    int                    running = 0, full_running = 0;
    i64                    start = 0, full_start = 0;
    u32                    counter = 0, full_counter = 0;
};

struct Step {
    i64   id = 0;
    Block block;
    u32   first_exit = 0, exits = 0;
    int   clip = -1;
    u32   function = 0;   // the one it calls
    bool  calls = false, calls_outside = false, parks = false, spawns = false;
    bool  needs_data = false;   // counts in its thread's data, or starts a thread that shares it
};

struct NameList { u64 type; std::vector<char*> names; };

inline constexpr u32 kNoStep = ~0u;

struct Program {
    int                      threads = 0, thread_data = 0;
    int                      node_bytes = 0;   // what the steps keep in a thread's node buffer at most
    u32                      data_size = 0, stopped_at = 0, thread_data_size = 0;
    u32                      arguments_at = 0, argument_bytes = 0;   // for each thread: its ThreadExtra, then the parameters of its call
    std::vector<u8>          initial;   // the script's data before its first step
    std::vector<Variable>    variables, setters, flags;   // as declared; by signed name; the flags alone
    std::vector<Function>    functions;
    std::vector<Step>        steps;
    i64                      nowhere = 0;   // where a function without a start begins: no step has this number
    std::vector<u32>         step_at;   // open hash: id -> step + 1
    std::vector<Exit>        exits;
    std::vector<Block>       values;
    std::vector<Clip>        clips;
    std::vector<Listener>    listeners;
    std::vector<Wait>        waits;
    std::vector<Watch>       watches;
    std::vector<Curve>       curves;
    std::vector<ShuffledStep> shuffles;
    std::vector<Counter>     events, limits;                     // in the script's data
    std::vector<Counter>     joins, whiles, for_loops, repeats;   // in a thread's data
    std::vector<CounterGroup> event_groups, variable_groups;
    std::vector<i64>         on_initialize, on_autorun, on_run;
    std::vector<std::pair<u64, i64>> on_checkpoint;
    std::vector<NameList>    names;

    std::vector<Ask>                   asks;
    std::vector<StepRun>               runs;
    std::vector<TraceCall>             traces;
    std::vector<std::vector<SpawnRow>> spawns;
    std::vector<std::vector<std::pair<u64, u64>>> cases;
    std::vector<u64>                   constants;
    std::vector<std::unique_ptr<u8[]>> memory;   // texts, fixed inputs, text buffers

    std::vector<u64>          step_types, expression_types;
    std::vector<Port>         ports;
    u32                       list_length = 0;   // the port of a list's length, when a guard asks for it
    std::vector<TypeLimit>    type_limits;
    std::vector<u32>          step_limit, expression_limit;   // by type, in type_limits
    std::vector<StepFn>       step_functions;
    std::vector<ExpressionFn> expression_functions;
    void*                     game[60] = {};

    void (*send)(Graph*, void*) = nullptr;   // where the script's own events go; null: straight to its event handler

    u32 find_step(i64 id) const {
        const u32 mask = static_cast<u32>(step_at.size()) - 1;
        for (u32 at = hash_of(id) & mask;; at = (at + 1) & mask) {
            const u32 found = step_at[at];
            if (found == 0) return kNoStep;
            if (steps[found - 1].id == id) return found - 1;
        }
    }
    const Function* function_named(u64 name) const {
        for (const Function& f : functions)
            if (std::ranges::find(f.names, name) != f.names.end()) return &f;
        return nullptr;
    }
    static u32 hash_of(i64 id) { return static_cast<u32>((static_cast<u64>(id) * 0x9E3779B97F4A7C15ull) >> 32); }
};

// The instructions a script may run at one game time.
inline u64 budget = 1'000'000;
// The lines of all scripts together in the game's log.
inline u32 log_lines_per_second = 200;
// How many threads may run inside each other, and the memory for their values, all scripts together.
inline constexpr u32 kNesting = 128;
inline constexpr u32 kFrameMemory = 1024 * 1024;
inline constexpr u32 kLargestFrame = 64 * 1024;
inline constexpr u32 kLargestSave = 786432 - 2;   // the game's buffer, without the game's own mark

extern LogFn write_log;

#ifdef SCRIPT_HOST_COUNTS_EXITS   // the comparison with the compiled scripts
inline std::vector<bool> exits_taken;
inline bool old_arguments_stay = false;   // as in the game's scripts: an argument a call leaves out is what lay there
inline void (*on_fault)(const char* why) = nullptr;
#else
inline constexpr bool old_arguments_stay = false;
#endif

// Where a compiled script crashes and this host goes on; only the comparison with the originals wants to know.
inline void compiled_script_crashes() {
#ifdef SCRIPT_HOST_COUNTS_EXITS
    if (on_fault) on_fault("the compiled script crashes there");
#endif
}

// The 35 entry functions, for one program.
template <class> struct ForProgram;
template <class R, class... A> struct ForProgram<R(A...)> { using type = R(const Program&, A...); };
#define DECLARE_ENTRY(name, slot, result, ...) ForProgram<result(__VA_ARGS__)>::type name;
SCRIPT_ENTRIES(DECLARE_ENTRY)
#undef DECLARE_ENTRY

i64 run_step(const Program& p, Thread& t, u32 step);          // a clip with its times
i64 run_step_inside(const Program& p, Thread& t, u32 step);   // a clip's step alone
i64 next_step(const Program& p, i64 from, u64 pin);

// The game's functions for the program's steps and expressions. False: the game lacks one of them.
bool bind(Program& p, const Bindings& game);

}  // namespace script_host
