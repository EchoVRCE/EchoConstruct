// What the host's own files share: threads, counters, the limits and the generated scripts' helper functions.
#pragma once

#include "program.hpp"

#include <cstring>

#ifdef _MSC_VER
#pragma warning(disable : 4505)   // each file uses some of the helpers only
#else
#pragma GCC diagnostic ignored "-Wunused-function"
#endif

#include "quest_numbers.hpp"

namespace script_host {

// The helpers' names for them.
using EXECUTION_THREAD = Thread;
#define refcount__ refcount
namespace {
static float xf_invtan(float x);
#include "fixed_runtime.inc"
}
#undef refcount__

// The parameters of a call lie behind this. Every thread that can write them holds the block.
struct ArgumentBlock { ArgumentBlock* next; u32 holders; bool taken; };
static_assert(sizeof(ArgumentBlock) == 16);

// Behind the script's data, where the game doesn't look: this, the counts of the limited types, a ThreadExtra for each
// thread, and for each thread the parameters of the function it calls.
struct Behind { i64 time; u64 left; ArgumentBlock* more; bool stopped, warned, mismatched; };
struct ThreadExtra {
    ArgumentBlock* arguments;       // of the call it makes
    ArgumentBlock* held;            // what its functioncalldata lies in; null: the game's memory, or none
    i64            result;          // its timeline's, when it has none
    i64            left_result;     // of timelines it has left while their threads still run
    int            left_running;
};
struct TypeCount { i64 time; u32 in_frame, in_all; };
inline Behind&    behind(const Program& p, Graph* g) { return *reinterpret_cast<Behind*>(g->data + p.stopped_at); }
inline TypeCount& type_count(const Program& p, Graph* g, u32 limit) { return reinterpret_cast<TypeCount*>(g->data + p.stopped_at + sizeof(Behind))[limit]; }
inline ThreadExtra& extra_of(const Program& p, const Thread& t) { return reinterpret_cast<ThreadExtra*>(t.graph->data + p.arguments_at)[&t - t.graph->threads]; }
inline char*      arguments_of(const Program& p, const Thread& t) { return reinterpret_cast<char*>(extra_of(p, t).arguments + 1); }
inline bool&      stopped(const Program& p, Graph* g) { return behind(p, g).stopped; }
inline int&  counter_at(void* base, u32 at) { return *reinterpret_cast<int*>(static_cast<char*>(base) + at); }
inline ThreadData* thread_data_at(const Program& p, Graph* g, int k) {
    return reinterpret_cast<ThreadData*>(static_cast<char*>(g->threaddata) + static_cast<u64>(k) * p.thread_data_size);
}

struct ShuffleRandom {
    int& state;
    unsigned operator()() {
        unsigned s = static_cast<unsigned>(state);
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        state = static_cast<int>(s);
        return s;
    }
};

// Up to the text's end, 63 characters at most.
inline void copy_text(char* to, const char* from) {
    if (to == from) return;
    unsigned n = 0;
    for (; n < 63 && from[n] != 0; ++n) to[n] = from[n];
    to[n] = 0;
}

Thread* arm_thread(const Program& p, Graph* g);
Thread* start_thread(const Program& p, Graph* g, i64 step);
i64     execute_thread(const Program& p, Thread& t);
void    end_thread(const Program& p, Thread& t);

// Where a thread reads and writes its function's parameters.
inline void hold_arguments(const Program& p, Thread& t, void* parameters, ArgumentBlock* block) {
    ThreadExtra& own = extra_of(p, t);
    if (own.held) --own.held->holders;
    if (block) ++block->holders;
    own.held = block;
    t.functioncalldata = parameters;
}

// Makes room for the parameters of the thread's next call. False: there is no memory.
bool another_block(const Program& p, Thread& t);
inline bool room_for_arguments(const Program& p, Thread& t) { return extra_of(p, t).arguments->holders == 0 || another_block(p, t); }

// Its data and its threads' data as before the first step.
void start_as_new(const Program& p, Graph* g);

// Ends the script for good, with one line in the game's log.
void stop_script(const Program& p, Graph* g, const char* why);

// Work that one instruction or event causes, as so many instructions.
inline void spend(const Program& p, Graph* g, u64 instructions) {
    u64& left = behind(p, g).left;
    left -= left < instructions ? left : instructions;
}

// False: this second's lines are used up.
bool may_log();

// Runs a value block; its bytes (64 at most) go to `result`. False: the script was stopped.
bool run_value(const Program& p, Thread& t, const Block& block, void* result);
bool is_true(const void* value, char type);

void start_listener(const Program& p, Graph* g, const Listener& listener, const GraphEvent& event);
bool start_watch(const Program& p, Graph* g, const Watch& watch, const void* value, u8 kind);

// Where the running blocks keep their values, one memory for each of the game's threads. A script that reaches another one
// through the game shares it with it.
struct Work { u8* memory; u32 used, depth; };
extern thread_local Work work;

// The type of the value one script passes to another or wants from it, for as long as the game hands it on. 0: a script of
// the game does, and the checker knows its kinds. `opened`: a call was reserved and nothing passed yet.
struct Passing { char type; bool refused, opened; };
extern thread_local Passing passing;

// One call from the game into a script. False: the script has no data or was stopped. Only a new game time fills its budget.
inline bool enter(const Program& p, Graph* g) {
    if (g->data == nullptr || stopped(p, g)) return false;
    Behind& own = behind(p, g);
    if (own.time != g->gametime) {
        own.time = g->gametime;
        own.left = budget;
    }
    return true;
}

inline constexpr actor_var_t kNobody{-1, -1, 0xFFFF, -1};

// The parameters of a call before its arguments: zeros, and no object.
inline void clear_arguments(const Function& f, char* block) {
    if (old_arguments_stay) return;
    std::memset(block, 0, f.block);
    for (const Parameter& param : f.params)
        if (param.kind == kActor) std::memcpy(block + param.at, &kNobody, sizeof kNobody);
}

}  // namespace script_host
