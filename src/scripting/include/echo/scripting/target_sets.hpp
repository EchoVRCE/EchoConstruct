#pragma once
// GOALFLASH-V3 §4.2: target sets. A unit node is repeated in place, once per runtime light or listed object, when
// the graph is generated; the set types live in graph_commands.hpp because the graph text carries them.
#include <algorithm>
#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo/scripting/graph_commands.hpp>

namespace echo::script {

struct LightTarget {
    u64                engine_id{};
    std::string        name;
    std::array<f32, 3> colour_linear{};
    f32                influence{};   // range² x intensity x max(colour); directionals rank first (§4.7 ladder)
    bool               directional{};
};

enum class ExpandMode : u8 {
    Ship,    // zero targets remove the unit; restores are re-read from (document, corpus)
    Check,   // editor checks: one representative copy per unit, never shipped; restores are the captured ones
};

class TargetSource {
public:
    virtual ~TargetSource() = default;
    virtual ExpandMode                        mode() const = 0;
    virtual std::span<const LightTarget>      runtime_lights() const = 0;   // document order
    virtual std::optional<std::array<f32, 4>> authored_value(u64 material, u64 parameter) const = 0;   // Check: nullopt
};

// The document's runtime lights (usage bit 0 set), in document order.
std::vector<LightTarget> runtime_lights_of(const model::Document&);
// Check mode, lights from the document, captured restores: O(lights), safe on the UI thread.
std::unique_ptr<TargetSource> doc_target_source(const model::Document&);

struct ExpandRules {
    std::size_t max_nodes{4096};
    std::size_t shard_max_nodes{300};
    std::size_t lights_max{0};   // 0: every runtime light
    f32         light_restore_scale{0.5f};
    // Object paths no script node can change in game yet, with the reason in the author's words (ruling §16): their rows
    // are never emitted, at instantiate or at export, and a warning names what was left out.
    std::vector<std::pair<ModelPath, std::string>> unsupported_paths;
    const std::string* unsupported(ModelPath path) const {
        const auto it = std::ranges::find(unsupported_paths, path, &std::pair<ModelPath, std::string>::first);
        return it == unsupported_paths.end() ? nullptr : &it->second;
    }
};
// data/scripts/target_sets.tsv rows `<key>\t<value>`.
Result<ExpandRules> load_expand_rules(const std::filesystem::path& tsv);
// The rules every expansion reads: target_sets.tsv beside the exe (script/scripts) or under data/scripts above the
// working folder, read once; set_expand_rules replaces them (tests, a data reload).
const ExpandRules& expand_rules();
void               set_expand_rules(const ExpandRules&);

// nullopt: the graph has no sets, and generate uses it as it is. `origin` gets copy id -> unit id for every copy
// whose id is not its unit's own.
Result<std::optional<AuthoredGraph>> expand_target_sets(const AuthoredGraph&, const model::Document&, const TargetSource&,
                                                        const ExpandRules&, std::vector<Diagnostic>& warnings,
                                                        std::unordered_map<u32, u32>* origin = nullptr);
// The Ship-mode node count, without cloning (panel status, instantiate).
std::size_t projected_set_nodes(const AuthoredGraph&, std::size_t runtime_light_count);
// The runtime-light indices a set takes out of `count`: all, or index % K == k for a shard.
std::vector<std::size_t> shard_lights(const TargetSet&, std::size_t count);
// Object sets shard the same way: a row stays when its index among the set's rows on the set's path is k mod K,
// so the objects graph splits into K graphs and a material edit rebuilds one of them.
bool in_shard(const TargetSet&, std::size_t index);

// SCR.SET.NO_SOURCE for the entries that ship code: the graph has sets and `targets` is not a Ship source.
std::optional<Diagnostic> ship_source_refusal(const AuthoredGraph&, const TargetSource* targets, std::string_view graph);

// The port of `node` a set fills per target, or nullptr.
const TargetSet* bound_port_set(const AuthoredGraph&, u32 node, std::string_view port);
// "each room light (138)" / "each ticked model (12)": what the panel shows in place of a bound port's literal.
std::string bound_port_label(const TargetSet&, std::size_t runtime_light_count);

// Repeats `node` so that it runs `count` times in a row: bind(g, node, 0) first, then each copy k (id `copy_id(g, k)`,
// with the node's literals, variable reads and input wires) is chained after the one before it and bound with
// bind(g, copy, k). bind returns a refusal sentence, empty when it took. count 0 is the caller's to handle.
using UnitCopyId = std::function<u32(const AuthoredGraph&, std::size_t k)>;
using UnitBind   = std::function<std::string(AuthoredGraph&, u32 node, std::size_t k)>;
std::string repeat_unit(AuthoredGraph&, u32 node, std::size_t count, const UnitCopyId& copy_id, const UnitBind& bind);

namespace detail {
enum class TargetSetMutant : u8 { None, ExpandTouchAll, ExpandPanelOnly, LightsAtCreate, RestoreCapturedOnly, NoRelink,
                                  CheckNeedsSource, CheckExpandsAll, ScaleFrozenAtCreate, ShardOverlap, RepeatUnitReorder,
                                  TsetWriteAlways, RemoveKeepsUnit, QuestNoTargets, PlayProviderNoCorpus };
void set_target_set_mutant(TargetSetMutant) noexcept;
TargetSetMutant target_set_mutant() noexcept;
// §7 D2's switch (ECHO_TSET_DISABLED=1 at start-up): the tset reader, writer and expansion are bypassed.
void set_tset_disabled(bool) noexcept;
bool tset_disabled() noexcept;
}  // namespace detail

}  // namespace echo::script
