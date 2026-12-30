// What the game hands a script and what a script hands back, the same on PC and Quest. The layouts are the ones
// emit_abi (src/scripting/codegen.cpp) writes into every script we build.
#pragma once

namespace script_host {

using i64 = long long;
using u64 = unsigned long long;
using u32 = unsigned int;
using u16 = unsigned short;
using u8 = unsigned char;

struct actor_var_t { i64 gamespace; int idx; int genidx; i64 nodeid; };
struct string_t { char data[64]; };
struct real2_t { float x, y; };
struct real3_t { float x, y, z; };
struct real4_t { float x, y, z, w; };
struct assetelement_t { i64 assettype, assetname, elementname, elementtype; };
struct memslot_t { int a; int b; };
static_assert(sizeof(actor_var_t) == 24 && sizeof(string_t) == 64 && sizeof(memslot_t) == 8);

struct Graph;

// The node counters follow at byte 12, one int each.
struct ThreadData { void* userdata; int refcount; };
inline constexpr u32 kThreadDataCounters = 12;

struct Thread {
    Graph* graph; ThreadData* data;
    i64 currentnode, nodestate, spawntime, timelinestarttime;
    i64 starttime, endtime, overridetime, spawnedthread;
    i64 sourceactor, sourcecomponent; i64* timeline_result;
    int *timeline_sentinel, *event_sentinel, *function_complete_sentinel;
    int *function_semaphor_sentinel, *while_sentinel, *forloop_sentinel;
    int *repeat_sentinel, *r15playcinobjective_sentinel;
    i64 iteratorcount; void* nodebuffer;
    i64 rootexternalfunctioncallmemslot, externalfunctioncallmemslot;
    void* functioncalldata; i64 updategroup;
    bool manualupdate, fastforward, initializeinprogress, needsdelayinit;
    int threadindex;
};
static_assert(sizeof(Thread) == 224);

struct Graph {
    const char* name; void* alloc; void* free_; void* context; u64 prefabid;
    void* lookup; void* lookupcontext; int seed; int nodesize; int maxinit; int maxupdate;
    i64 starttime, deltatime, gametime;
    bool aborting, loadedsave, shuttingdown, initstarted; int pad_;
    char* data; Thread* threads; void* threaddata; void* debugctxt;
};
static_assert(sizeof(Graph) == 136);

struct GraphEvent { i64 name; actor_var_t actor; i64 actorname; i64 component; u64 userdata; };
static_assert(sizeof(GraphEvent) == 56);

struct Bindings { void* slot[60]; };

using StepFn = i64 (*)(Thread&, void*);
using AnswerFn = void (*)(void* inputs, i64 name, int type, void* dest);
using ExpressionFn = void (*)(Thread&, void* out, void* inputs, AnswerFn);
using SetFn = void (*)(void* buffer, int offset, void* value);
using LookupStepFn = StepFn (*)(i64 type);
using LookupExpressionFn = ExpressionFn (*)(i64 type);
using BindFn = void (*)(i64 type, const char* port, int value_type, int* offset, SetFn* set);
using LogFn = void (*)(const char* script, int level, const char* format, ...);
using AllocFn = void* (*)(void* context, u64 size);
using FreeFn = void (*)(void* context, void* memory);

// The slots the game fills.
enum GameSlot {
    kSlotLookupStep = 0, kSlotLookupExpression = 1, kSlotBindStep = 2, kSlotBindExpression = 3, kSlotLog = 12,
    kSlotExists = 31, kSlotGroup = 32, kSlotReserve = 33, kSlotFreeSlot = 34, kSlotGetParam = 35, kSlotSetParam = 36,
    kSlotCall = 37, kSlotUpdateGroup = 38, kSlotSentinel = 39, kSlotOwnThread = 40, kSlotCues = 42,
};

// The game's record of a loaded script, around the table it hands to setup_bindings.
inline constexpr int kRecordToHash = 0x38;
inline constexpr int kRecordToModule = 0x70;
inline constexpr int kRecordToBindings = 0x78;

// X(name, slot, result, parameters...): the 35 functions a script binds.
#define SCRIPT_ENTRIES(X)                                                                 \
    X(allocate, 4, void, Graph*)                                                          \
    X(initialize, 5, i64, Graph*)                                                         \
    X(checkpoint, 6, void, Graph*, i64)                                                   \
    X(autorun, 7, void, Graph*)                                                           \
    X(run, 8, void, Graph*)                                                               \
    X(stop, 9, void, Graph*)                                                              \
    X(shutdown, 10, void, Graph*)                                                         \
    X(update, 11, int, Graph*)                                                            \
    X(save, 13, void, Graph*, char*, int*)                                                \
    X(load, 14, void, Graph*, char*, int*)                                                \
    X(get_variable, 15, int, Graph*, i64, i64, void*)                                     \
    X(set_variable, 16, int, Graph*, i64, i64, void*, bool*, i64)                         \
    X(function_exists, 17, bool, u64)                                                     \
    X(function_num_params, 18, u64, u64)                                                  \
    X(function_param_name, 19, u64, u64, u64)                                             \
    X(function_param_type, 20, u64, u64, u64)                                             \
    X(function_get_param, 21, void, Graph*, u64, u64, const void*, void*)                 \
    X(function_set_param, 22, void, u64, u64, void*, void*)                               \
    X(function_call, 23, bool, Graph*, u64, int*, void*, i64, u64, i64, u64, bool)        \
    X(function_rebind, 24, void, Graph*, void*, void*, i64)                               \
    X(function_shutdown_threads, 25, void, Graph*, i64)                                   \
    X(jump_threads_to_time, 26, void, Graph*, i64, i64)                                   \
    X(short_circuit_timelines, 27, void, Graph*, i64)                                     \
    X(manual_update_function_thread, 28, void, Graph*, void*)                             \
    X(manual_update_update_group, 29, void, Graph*, i64)                                  \
    X(clear_update_group, 30, void, Graph*, i64)                                          \
    X(thread_count, 43, int)                                                              \
    X(thread_data_count, 44, int)                                                         \
    X(global_data_len, 45, u64)                                                           \
    X(thread_data_len, 46, u64)                                                           \
    X(state_names, 47, void, i64, i64**, i64**, int*)                                     \
    X(state_components, 48, void, i64**, int*)                                            \
    X(send_event, 49, void, Graph*, void*)                                                \
    X(debug_names, 50, int, i64, char***, int*)                                           \
    X(metadata, 51, int, i64, i64, void*)

}  // namespace script_host
