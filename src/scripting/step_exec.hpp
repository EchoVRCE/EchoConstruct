#pragma once
// Runs one step's body symbolically, every path of it, and says what the step does to the script: what it
// stores where, the exit it takes, and whether a delayed init holds it back. The instructions that
// compute it do not matter, only their effect; anything whose effect is not known refuses the step.

#include "flow_kinds/recognizer.hpp"

#include <string>
#include <vector>

namespace echo::script::flow {

enum class StepBase : u8 { None, Thread, Graph, Data, CallData, Frame, Image };

// One byte of a value.
struct StepByte {
    enum class Kind : u8 {
        Unknown,    // never written, or left behind by a call
        Constant,   // `at` is the byte
        Pointer,    // byte `part` of the address base + at
        Distance,   // byte `part` of the address base + at less the address other + 0
        Loaded,     // the byte the step found at base + at
        Buffer,     // byte `at` of what the node's own accessor stored through its first argument
        Returned,   // byte `part` of what the node's own accessor returned
        Computed    // worked out from values the step read
    };
    Kind     kind = Kind::Unknown;
    StepBase base = StepBase::None, other = StepBase::None;
    u8       part = 0;
    i64      at = 0;
    bool operator==(const StepByte&) const = default;
};

struct StepStore {
    StepBase              base;   // Data or CallData
    i64                   offset;
    std::vector<StepByte> bytes;  // contiguous, the value left there once the step is over
};

struct StepEffects {
    bool                   delayinit = false;   // while the thread asks for a delayed init the step returns -1 and stores nothing
    i32                    exit = 0;            // the pin otherwise
    std::vector<StepStore> stores;              // by base and offset
};

// nullopt, with the reason in `why`, when any path does something the reader has no name for.
std::optional<StepEffects> run_step(const BodyCtx& body, std::string& why);

// The dispatch table's last entry: a step no recognizer claims, named by its effects.
bool recognize_step_effects(const BodyCtx& body, FlowNodeRow& out);

// A row another recognizer claimed by the look of a value the step computes inline, without what the kind
// needs: the effects replace it when they say what the step is.
void complete_by_effects(const BodyCtx& body, FlowNodeRow& row);

}  // namespace echo::script::flow
