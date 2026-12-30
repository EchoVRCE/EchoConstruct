#pragma once

// S3 P11: how many bytes a module's save can take. The engine keeps each script's save in a buffer of
// kSaveBufferBytes (CScriptCS SaveLoad) and refuses a bigger one, so an authored script whose save could
// outgrow it is flagged before it ships. The layout is counted from the same plans codegen_saveload.cpp's
// save_graph writer is emitted from; the byte sizes per entry are that writer's.

#include <echo/scripting/graph_commands.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

inline constexpr u64 kSaveBufferBytes = 786432;

// S3 I-S8: what save_graph writes for one module, as counts.
struct SaveLayout {
    struct Section {
        std::string name;
        u32         entries{};
        u32         value_bytes{};   // per entry, after its u64 key; a text entry is sized by `text` instead
        bool        text{};          // up to kMaxVariableText bytes and a NUL
        u32         groups{};        // delegate groups: a {u64 group, i32 count} header each
        friend bool operator==(const Section&, const Section&) = default;
    };
    u32                  version_seed_bytes{5};
    std::vector<Section> sections;   // the 17, in stream order
    u32                  thread_pool{};
    u32                  thread_data_pool{};
    u32                  while_nodes{};
    u32                  join_nodes{};
    u32                  forloop_nodes{};
    u32                  repeat_nodes{};
    u32                  shuffle_exits{};   // every shuffle's exit count, summed: the dealt exits a save may carry
    u32                  call_nodes{};
    std::vector<u32>     call_param_blocks;   // bytes of each own function's saved {name, type, value} block
    u32                  external_call_nodes{};
    friend bool operator==(const SaveLayout&, const SaveLayout&) = default;
};

Result<SaveLayout> save_layout(const ScriptGraph&, const SchemaTable&);
// The module generate() would emit for this graph: the same lowering, the same plans.
Result<SaveLayout> save_layout(const AuthoredGraph&, const NodeCatalog&, const model::Document&, std::string_view asset,
                               const EventRegistry* events = nullptr);

// Every thread of the pool running and parked on its costliest node, every text at full length, all thread
// data live: no save of the module is larger.
u64 save_bound(const SaveLayout&);
// No running thread, no live thread data, every text empty: no save of the module is smaller.
u64 save_floor(const SaveLayout&);

namespace detail {
enum class SaveBudgetMutant : u8 { None, BoundDropsThreads };
inline SaveBudgetMutant g_save_budget_mutant = SaveBudgetMutant::None;
}  // namespace detail

}  // namespace echo::script
