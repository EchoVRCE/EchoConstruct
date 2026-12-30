#pragma once
// The object-needs registry (FW design 2.1): what each object kind needs to work, read by the Inspector checklist,
// the Problems list (producer "needs"), templates and the agent. Pure: no ImGui.
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>
#include <ui/content_stamp.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/finding_producers.hpp>
#include <ui/preflight.hpp>

namespace echo::model { class CompoundCommand; }
namespace echo::kits { struct CarriedSourceRow; }
namespace echo::persist { struct ModeChecklist; }
namespace echo::persist { struct AuthoredCommand; }
namespace echo::script { struct StarterLibrary; }

namespace echo::ui {
class EditorController;
class NameTable;
}

namespace echo::ui::needs {
enum class Check : u8 { Component, FieldSet, RefResolves, Listener, OwnsShape, LevelRole, Script, Model, StarterParam, ResourceKey };
enum class FixKind : u8 { None, AddComponent, SetDefault, Pick, PlaceKit, AttachGraph, OpenPanel };
enum class NeedState : u8 { Met, Unmet, Unknown };
using evidence::Evidence;

struct NeedRule {
    std::string id;            // "TRIGGER.LISTENER"; finding code "OBJ.NEED." + id
    CsNameHash  kind{};        // the kind's primary component system; 0 for a volume: or pending: kind
    std::string kind_name;     // "CEventCR" | "volume:out_of_bounds_return" | "pending:<why no object is bound yet>"
    Check       check{};
    std::string subject;
    Severity    severity{Severity::Warning};
    FixKind     fix{};
    std::string fix_arg;
    Evidence    evidence{Evidence::Verified};
    std::string sentence;
    bool        census{};
};
struct NeedResult {
    const NeedRule* rule{};    // valid while generation() is unchanged
    NeedState       state{};
    std::string     detail;    // the missing thing by its real name, never a hash
    std::vector<std::string> existing_codes;   // built-in findings folded in for this actor
};
struct KindRequired { CsNameHash kind{}; std::string kind_name; std::vector<std::pair<CsNameHash, std::string>> components; };
struct NeedsCensus  { std::vector<CsNameHash> priority; std::vector<KindRequired> kinds; u64 generation{}; };

class NeedsRegistry {
public:
    static Result<NeedsRegistry> parse(std::span<const std::pair<std::string, std::string>> files);   // (file name, text)
    static Result<NeedsRegistry> load(const std::filesystem::path& data_dir);
    void set_census(const NeedsCensus&);                                   // bumps generation()
    std::span<const NeedRule* const> rules_for(CsNameHash kind) const;     // O(1)
    std::span<const NeedRule* const> rules_for_volume(std::string_view volume_kind) const;   // O(1)
    u64 generation() const noexcept;                                       // bumps on load, reload and census

    // The census's kind priority (the order kind_of tries an actor's components); empty before the census.
    std::span<const CsNameHash> priority() const noexcept { return priority_; }
    // Every rule, file rows first in file order, then census rows.
    std::span<const NeedRule* const> all() const noexcept { return all_; }
    const NeedRule* find(std::string_view id) const;
    bool census_ready() const noexcept { return census_ready_; }

    NeedsRegistry() = default;
    NeedsRegistry(NeedsRegistry&&) noexcept;
    NeedsRegistry& operator=(NeedsRegistry&&) noexcept;
    NeedsRegistry(const NeedsRegistry&) = delete;
    NeedsRegistry& operator=(const NeedsRegistry&) = delete;

private:
    void rebuild_index();

    std::vector<std::unique_ptr<NeedRule>> file_rules_;
    std::vector<std::unique_ptr<NeedRule>> census_rules_;
    std::vector<const NeedRule*>           all_;
    std::vector<std::pair<CsNameHash, std::vector<const NeedRule*>>>  by_kind_;     // sorted by kind
    std::vector<std::pair<std::string, std::vector<const NeedRule*>>> by_volume_;   // sorted by volume kind key
    std::vector<CsNameHash> priority_;
    bool census_ready_{};
    u64  generation_{};
};
// What evaluation reads. Built from producer_context(c) and one cached preflight run; never from a second source.
struct NeedContext {
    const model::Document&            doc;
    const ProducerContext&            session;      // graphs, events (null graphs: listener/script/starter-param Unknown)
    std::span<const PreflightFinding> existing;     // built-in findings
    const ActorFindingIndex*          by_actor{};   // null: folding is skipped (state still computed)
    // level-role: the mode checklist and the level's carried CR rows, as the validator counts roles.
    // Null checklist: level-role answers Unknown naming the file that did not load.
    const persist::ModeChecklist*           checklist{};
    std::span<const kits::CarriedSourceRow> carried{};
    // starter-param: the Graph panel's starters. Null: Unknown naming data/scripts/starters.tsv.
    const script::StarterLibrary*           starters{};
    // the session's names, for resource-key readers that classify keys by them. Null: those readers answer Unknown.
    const NameTable*                        names{};
    // Whether the game itself has an object with exactly these components, which then lacks none. Null: not known.
    // While the game's objects are still being counted, its own are taken to be right; the list says it is counting.
    bool counting{};
    bool (*game_ships_like)(const model::Actor&){};
    std::optional<ContentStamp> content{};   // what `doc` holds but for where it stands; nullopt: not known, nothing is kept
};

// resource-key (FWR-67): the packet that stores resource keys in a field registers a reader under the name a needs.d
// row gives as its subject, so the row can require that every key the field holds resolves. Kind `any` puts the row
// on every object; the reader answers an object that does not hold the field with no keys.
enum class KeyOwner : u8 { Game, Map };   // Map: the key must be the name of one of the map's resources
struct HeldKey {
    u64      key{};
    KeyOwner owner{KeyOwner::Map};
};
struct HeldKeys {
    std::vector<HeldKey> keys;
    std::string          unknown;   // set: why the keys cannot be told apart now, in user words (state Unknown)
};
using ResourceKeyReader = HeldKeys (*)(const NeedContext&, const model::Actor&);
struct ResourceKeyFieldRegistration {
    // `label` is the field in user words, plural: "display slot picks"
    ResourceKeyFieldRegistration(std::string_view name, std::string_view label, ResourceKeyReader);
};
// The level roles are counted inside (persist::held_roles), once per level_findings call, not per actor.
std::vector<NeedResult> evaluate(const NeedsRegistry&, const NeedContext&, const model::Actor&);
// The parts the game's own objects of the actor's kinds always carry and the actor doesn't.
std::vector<CsNameHash> missing_parts(const NeedsRegistry&, const model::Actor&);
void level_findings(const NeedsRegistry&, const NeedContext&, std::vector<PreflightFinding>& out, ProducerPieces* = nullptr);   // Unmet only
// One fix inside an open compound (template placement, multi-actor fixes), authored against the level as the
// compound leaves it, so it sees an actor the compound creates. Pick fixes need `picked` (an event literal,
// "actor:<nodeid>", a sound symbol, a number or the Inspector's name for the value). A text that is not a value of
// the field is refused OBJ.NEED.VALUE in real words. A place-kit fix is its own undo step: here it refuses
// OBJ.NEED.KIT_STEP, and apply_need_fixes places the kit once for every object that asked.
Status apply_need_fix_into(model::CompoundCommand&, EditorController&, ActorId, const NeedRule&,
                           std::optional<std::string> picked = std::nullopt);
// FWR-56: the one actor's fix apply_need_fix_into composes, authored against `doc` and not applied, for a caller that
// joins it to an undo entry of its own (EditorController::join_last_placement). Same refusals.
Result<persist::AuthoredCommand> author_need_fix(const model::Document& doc, ActorId, const NeedRule&,
                                                 std::optional<std::string> picked = std::nullopt);
// One undo step for one or many actors ("Fix for all N"); refuses the whole step if any actor refuses, naming it.
Status apply_need_fixes(EditorController&, std::span<const ActorId>, const NeedRule&,
                        std::optional<std::string> picked = std::nullopt);
NeedsRegistry& editor_registry();
// The fix of finding `code` ("OBJ.NEED.<id>") on `ids` through apply_need_fixes. `unattended` (a Problems click or
// "Fix all safe") refuses every fix auto_fixable does not allow; the agent passes false and may give `picked`.
Status apply_need_fix_by_code(EditorController&, std::string_view code, std::span<const ActorId>,
                              std::optional<std::string> picked, bool unattended);

std::string finding_code(const NeedRule&);   // "OBJ.NEED." + id
// The fix a Problems row may run without asking: AddComponent, SetDefault and PlaceKit; never Pick.
bool auto_fixable(FixKind) noexcept;

namespace detail {
// Must-fail arms of fw_needs_tests (FW design 6.3).
enum class NeedsMutant : u8 { None, UnknownFieldAccepted, ListenerIgnored, DuplicateCode, PickAutoFixed, Realloc,
                              Disagree, ThreeUndos, NoneValueSet, PlaceKitStub, ValueUnchecked, ComposeOutside,
                              CensusHashId, CarriedIgnored, DataCheckSkipped, GraphListenerIgnored, FoldHides,
                              NoCountingLine, InfoEverywhere };
inline NeedsMutant g_needs_mutant = NeedsMutant::None;
}  // namespace detail
}  // namespace echo::ui::needs
