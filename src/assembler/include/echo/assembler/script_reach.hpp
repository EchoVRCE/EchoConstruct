#pragma once
// Which objects of the level a script can reach (QUEST-PLAN-AUDIT Q3-1). The Quest merge keeps them separate, and the
// visibility build lets them neither hide others nor be hidden.
#include <bitset>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::script {
class GraphStore;
class NodeCatalog;
}  // namespace echo::script

namespace echo {
struct CompiledScript;

// Finds 64-bit ids at any byte offset, in one pass over the bytes however many ids there are.
class IdScan {
public:
    explicit IdScan(std::span<const u64> ids) : ids_(ids.begin(), ids.end()), maybe_(std::make_unique<std::bitset<kSlots>>()) {
        for (const u64 id : ids) maybe_->set(slot(id));
    }
    bool contains(u64 id) const { return maybe_->test(slot(id)) && ids_.contains(id); }
    template <typename Visit>
    void scan(std::span<const u8> bytes, Visit&& found) const {
        for (std::size_t at = 0; at + sizeof(u64) <= bytes.size(); ++at) {
            u64 value;
            std::memcpy(&value, bytes.data() + at, sizeof value);
            if (contains(value)) found(value);
        }
    }

private:
    static constexpr std::size_t kSlots = 1u << 18;
    static std::size_t slot(u64 id) noexcept { return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> 46); }

    std::unordered_set<u64>              ids_;
    std::unique_ptr<std::bitset<kSlots>> maybe_;
};

struct ScriptReachInput {
    const model::Document*               document{};
    const script::GraphStore*            graphs{};    // null: the caller holds none, and what a graph names is missed
    const script::NodeCatalog*           catalog{};   // needed as soon as there is a graph
    std::span<const CompiledScript>      scripts;     // PC modules: a Quest build splits constants, so never scan that one
    std::span<const std::span<const u8>> files;       // stock modules the level runs, rules files
    std::span<const std::string>         file_names;  // empty, or one shown name per file
    const std::unordered_set<u64>*       hosts{};     // not null: of components, only these objects' count, and they reach themselves
};

struct ScriptReach {
    std::vector<u64>         actors;       // nodeids, sorted
    std::vector<std::string> scripts;      // beside `actors`: the first script that names each; empty when a component does
    std::string              any_actor;    // not empty: a script picks objects while the game runs, and this says which script
    std::string              any_script;   // that script's name; empty when any_actor has another cause

    bool reaches(u64 nodeid) const;
};

// Every actor a component value, a project graph or a module names, by id or by name, and everything parented to one.
ScriptReach script_reach(const ScriptReachInput&);

}  // namespace echo
