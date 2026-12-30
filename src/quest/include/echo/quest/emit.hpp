#pragma once
// The emitter's shared types (Q1). The Quest export entry point is emit_quest (emit_quest.hpp); the step rules
// (rules.hpp) receive an EmitContext.
#include <span>
#include <string_view>
#include <vector>

#include <echo/platform/platform.hpp>
#include <echo_contracts.hpp>

namespace echo {
struct CompiledScript;
namespace dist { class StockIndex; }
}  // namespace echo

namespace echo::quest {

using platform::Platform;

// E0 engine-absent, E1 engine-present but corpus-unwitnessed, L layout-identical, T transform, S stock-carried.
enum class TypeClass : u8 { E0, E1, L, T, S };

// D1 ships L, T and S; D2 adds E1 (retyped with a Warning naming the headset check). E0 is never allowed.
enum class Scope : u8 { D1, D2 };

bool class_allowed(TypeClass, Scope) noexcept;
std::string_view type_class_name(TypeClass) noexcept;

struct PlatformCorpus;   // the target platform's stock files (Q2)
class LevelRoster;       // PC level -> its target twin (Q3)
struct TypeClassTable;   // type hash -> TypeClass, from the census (Q9)

struct EmitRow {
    u64 type;
    u64 name;
    std::vector<u8> bytes;
};

struct EmitContext {
    Platform target;
    const dist::StockIndex& pc_stock;
    const dist::StockIndex& target_stock;
    const PlatformCorpus& target_corpus;
    const LevelRoster& roster;
    const TypeClassTable& classes;
    Scope scope;
};

}  // namespace echo::quest
