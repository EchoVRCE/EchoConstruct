// The emitted module ABI as the harness drives it, shared by --literals and --helper-exec.
#pragma once

#include <echo_contracts.hpp>

namespace module_abi {
using echo::i64;
using echo::u64;

// Mirrors of the emitted ABI (codegen.cpp emit_abi), with the same measured sizes.
struct Graph {
    const char* name; void* alloc; void* free_; void* context; u64 prefabid;
    void* lookup; void* lookupcontext; int seed; int nodesize; int maxinit; int maxupdate;
    i64 starttime; i64 deltatime; i64 gametime;
    bool aborting; bool loadedsave; bool shuttingdown; bool initstarted; int pad_;
    void* data; void* threads; void* threaddata; void* debugctxt;
};
static_assert(sizeof(Graph) == 136);
struct Thread {
    Graph* graph; void* data;
    i64 currentnode, nodestate, spawntime, timelinestarttime, starttime, endtime, overridetime,
        spawnedthread, sourceactor, sourcecomponent;
    void* timeline_result; void* sentinels[8];
    i64 iteratorcount; void* nodebuffer;
    i64 rootexternalfunctioncallmemslot, externalfunctioncallmemslot;
    void* functioncalldata; i64 updategroup;
    bool manualupdate, fastforward, initializeinprogress, needsdelayinit;
    int threadindex;
};
static_assert(sizeof(Thread) == 224);
struct Bindings { void* slot[60]; };

// The variable kinds as codegen_vars.cpp dispatches them (size, type hash), for probing.
struct Kind { const char* name; unsigned size; u64 typehash; };
constexpr Kind kKinds[] = {
    {"actor", 24, 0xE32DC7DBDA9B4BA2ULL},  {"flag", 1, 0xC8C33E483C7F1FB7ULL},
    {"real", 4, 0xC8C33E4828761FBCULL},    {"int", 4, 0xC8E8D0B1A899ECFEULL},
    {"symbol", 8, 0x41D2D42417210812ULL},  {"string", 64, 0x41D2D429082A0919ULL},
    {"real3", 12, 0xE32DC7C8DC8E48E3ULL},  {"real4", 16, 0xE32DC7C8DC8E48E4ULL},
    {"real2", 8, 0xE32DC7C8DC8E48E2ULL},   {"soundsymbol", 4, 0xC9B9CF7ABAD53918ULL},
    {"rotation", 16, 0x24E280163DF68B68ULL}, {"assetelement", 32, 0x1EF60D6CAA3AE73AULL},
};
}  // namespace module_abi
