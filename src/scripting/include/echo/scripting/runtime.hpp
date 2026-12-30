#pragma once

// The emitted module's RUNTIME -- the part of a script DLL that is NOT generated from the graph.
//
// ★ EVERY OFFSET BELOW IS MEASURED, NOT COPIED. The layouts come from the TPI stream of the 567
//   shipped WINDOWS PDBs (`EXECUTION_THREAD` 32 members, 0 disagreements; `EXECUTION_THREAD_DATA`'s
//   fixed prefix in 566 of 567), and the `static_assert`s below hold this declaration to them. The
//   ARM64 build carries the same structs with better names and DIFFERENT numbers; none of it is
//   used here. ★ NOT ONE BYTE OF SHIPPED CODE IS REPRODUCED: the bodies are written from what the
//   shipped functions DO.
//
// ★ THE THREE CLASSES, carried explicitly because they have different verification stories:
//
//   1. GENERATED -- `execute_thread`, `next_node`, `execute_node`, `allocate_graph`,
//      `initialize_graph`. These are NOT here. They are emitted from the graph by `codegen.hpp` and
//      verified by round trip: emit, compile, lift, compare.
//   2. FIXED TEMPLATE, ORACLE-VERIFIABLE -- `free_thread` alone. 199 bytes with ONE distinct length
//      in all 567 modules, and it passes all three execution preconditions in all 567, so it can be
//      differentially verified against the shipped implementation.
//   3. FIXED-ISH, NOT ORACLE-VERIFIABLE -- `init_allocate`, `allocate_thread`, `start_thread`,
//      `execute_thread_initialize`. Implementable from reading, but each fails a precondition, so
//      each carries `[IMPLEMENTED, NOT DIFFERENTIALLY VERIFIED]` and the reason. ★ AN HONEST TAG
//      BEATS AN UNAVAILABLE ORACLE; what it must never do is sit in the same list as class 2.

#include <echo_contracts.hpp>

#include <cstddef>

namespace echo::script::runtime {

// The per-thread data block. Its TAIL is generated -- one field per script variable and per
// while/forloop counter -- so only the PREFIX is declared. `userdata__` at 0 and `refcount__` at 8
// were read from 566 of 567 shipped PDBs; the counters start at 12, in the prefix's padding, so
// `thread_data_len` is 12 + 4 * (while + for) rounded up to 8 (567 of 567).
struct ThreadData {
    void* userdata;
    i32   refcount;
    i32   pad_;
};
static_assert(sizeof(ThreadData) == 16, "the fixed prefix is 16 bytes: 8 + 4 + 4 pad");
static_assert(offsetof(ThreadData, refcount) == 8, "refcount__ measured at 8 in 566 of 567 PDBs");

// EXECUTION_THREAD, 224 bytes. Every offset below is asserted against the measured value, so a
// mis-declared field is a compile error rather than a silent memory corruption in-engine.
struct Thread {
    void* graph;
    ThreadData* data;
    i64 currentnode;
    i64 nodestate;
    i64 spawntime;
    i64 timelinestarttime;
    i64 starttime;
    i64 endtime;
    i64 overridetime;
    i64 spawnedthread;
    i64 sourceactor;
    i64 sourcecomponent;
    i64* timeline_result;
    i32* timeline_sentinel;
    i32* event_sentinel;
    i32* function_complete_sentinel;
    i32* function_semaphor_sentinel;
    i32* while_sentinel;
    i32* forloop_sentinel;
    i32* repeat_sentinel;
    i32* r15playcinobjective_sentinel;
    i64 iteratorcount;
    void* nodebuffer;
    i64 rootexternalfunctioncallmemslot;
    i64 externalfunctioncallmemslot;
    void* functioncalldata;
    i64 updategroup;
    bool manualupdate;
    bool fastforward;
    bool initializeinprogress;
    bool needsdelayinit;
    i32 threadindex;
};

static_assert(sizeof(Thread) == 224, "EXECUTION_THREAD is 224 bytes in all 567 shipped PDBs");
static_assert(offsetof(Thread, graph) == 0);
static_assert(offsetof(Thread, data) == 8);
static_assert(offsetof(Thread, currentnode) == 16);
static_assert(offsetof(Thread, nodestate) == 24);
static_assert(offsetof(Thread, spawntime) == 32);
static_assert(offsetof(Thread, timelinestarttime) == 40);
static_assert(offsetof(Thread, starttime) == 48);
static_assert(offsetof(Thread, endtime) == 56);
static_assert(offsetof(Thread, overridetime) == 64);
static_assert(offsetof(Thread, spawnedthread) == 72);
static_assert(offsetof(Thread, sourceactor) == 80);
static_assert(offsetof(Thread, sourcecomponent) == 88);
static_assert(offsetof(Thread, timeline_result) == 96);
static_assert(offsetof(Thread, timeline_sentinel) == 104);
static_assert(offsetof(Thread, event_sentinel) == 112);
static_assert(offsetof(Thread, function_complete_sentinel) == 120);
static_assert(offsetof(Thread, function_semaphor_sentinel) == 128);
static_assert(offsetof(Thread, while_sentinel) == 136);
static_assert(offsetof(Thread, forloop_sentinel) == 144);
static_assert(offsetof(Thread, repeat_sentinel) == 152);
static_assert(offsetof(Thread, r15playcinobjective_sentinel) == 160);
static_assert(offsetof(Thread, iteratorcount) == 168);
static_assert(offsetof(Thread, nodebuffer) == 176);
static_assert(offsetof(Thread, rootexternalfunctioncallmemslot) == 184);
static_assert(offsetof(Thread, externalfunctioncallmemslot) == 192);
static_assert(offsetof(Thread, functioncalldata) == 200);
static_assert(offsetof(Thread, updategroup) == 208);
static_assert(offsetof(Thread, manualupdate) == 216);
static_assert(offsetof(Thread, fastforward) == 217);
static_assert(offsetof(Thread, initializeinprogress) == 218);
static_assert(offsetof(Thread, needsdelayinit) == 219);
static_assert(offsetof(Thread, threadindex) == 220);

// ★ CLASS 2 -- the one function that is both a fixed template and legal to execute as an oracle.
//
// Retires the thread: mark it as having no current node, release the shared data block and every
// sentinel it is holding a reference to, and invalidate both external-call memslots. Each release
// is decrement-then-null, so calling it twice releases nothing the second time -- which is what
// makes it safe on a thread the engine may retire again.
void free_thread(Thread& thread) noexcept;

}  // namespace echo::script::runtime
