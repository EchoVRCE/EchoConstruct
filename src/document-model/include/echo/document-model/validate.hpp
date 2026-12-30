#pragma once

// The Issues panel's rules: problems the game would hit at load or in play, found while editing and
// worded for the map maker. Each issue is one plain sentence, a fix, and the objects to select.
//
// Incremental: `apply` re-reads only the actors a delta batch names, re-checks them and the actors
// whose issues read them (children, cycle members, users of a changed resource, namesakes), and
// rebuilds the level-wide rules from indexes it keeps. A move re-reads only the moved actors' poses.
// The result always equals `reset` on the same document and context.

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/document-model/carried.hpp>
#include <echo/document-model/platform_points.hpp>
#include <echo/document-model/scene_delta.hpp>
#include <echo_contracts.hpp>

namespace echo::model {
class DocIndex;

// A component the game looks up on its own actor while the level loads; without it the load stops.
struct GameNeededComponent {
    CsNameHash       system{};
    Symbol64         instance{};   // zero: any component of `system` on the actor
    std::string_view what;         // "sound emitter"
    std::string_view why;          // completes "which the game needs for ..."
};
// sound_owners: the nodeids owning a CR15NetCustomization or CDialogue2 record in the level's carried files, sorted.
std::vector<GameNeededComponent> game_needed_components(const Actor&, std::span<const u64> sound_owners);
bool game_needs(const Actor&, const ComponentInstance&, std::span<const u64> sound_owners);


// A one-click fix the issue offers beyond adds_spawns and restores_kit (ui::PreflightFix MoveToTop, GiveFreeSpawnIds,
// MakeMovable, MakePrimarySpawn).
enum class IssueFix : u8 { None, MoveToTop, GiveFreeSpawnIds, MakeMovable, MakePrimarySpawn };

struct ValidationIssue {
    Severity                 severity{Severity::Blocking};
    std::string              code;       // stable, e.g. "VAL.SPAWN.TOO_FEW"
    std::string              message;    // one sentence naming the object and the problem
    std::string              fix;        // one sentence: what to do about it
    std::vector<ActorId>     actors;     // selected when the issue is clicked; may be empty
    std::vector<std::string> details;    // extra lines (a list of kinds), shown on demand
    bool                     adds_spawns{};   // offers the one-click "Add spawn points" (Validator::spawn_shortfall)
    std::string              restores_kit;    // offers the one-click "Restore": this kit, inserted missing-only, puts it back
    IssueFix                 quick_fix{};
    std::vector<CsNameHash>  adds_components;   // offers "Add missing components" (ui::PreflightFix::AddComponents) with these

    friend bool operator==(const ValidationIssue&, const ValidationIssue&) = default;
};

// The game mode the level is checked against: the stored mode (LevelFacts::mode), else inferred from
// its content: goals make an arena, a balance list naming a "<level>_map_settings" file makes a combat
// map, and anything else is social (FROMSCRATCH_PLAN §10.5; CR15TriggerCR is the grenade remote).
enum class LevelMode : u8 { Arena, Combat, Social };

// One data/modes/requirements.tsv row counted against the level (persist::mode_evidence).
struct ModeRowResult {
    StoredMode  mode{StoredMode::Unset};
    std::string id, kind, subject, sentence, kit;
    Severity    severity{Severity::Blocking};
    u32         have{}, min{};
    std::string objective;                 // "" | capture_point | payload: the row's kit is that sub-mode's
    bool        objective_present{true};   // the level holds an actor of that objective

    friend bool operator==(const ModeRowResult&, const ModeRowResult&) = default;
};

// A combat objective naming something the map does not hold (persist::mode_evidence).
struct ObjectiveGap {
    // TrackEndNoEvent (FWR-77): the end the cart reaches sends no completion event, so reaching it ends nothing.
    enum class Kind : u8 { CaptureZone, TrackStart, TrackNext, TrackCut, TrackEndNoEvent };
    Kind kind{Kind::CaptureZone};
    u64  nodeid{};   // the capture volume, payload cart or track point (TrackCut: where the track stops early)
    u64  target{};   // the zone shape or track point it names

    friend bool operator==(const ObjectiveGap&, const ObjectiveGap&) = default;
};

// What the mode rules read beyond the Document's own tables (persist::mode_evidence).
struct ModeEvidence {
    bool                       lists_map_settings{};   // a BalanceSettings list names a "<level>_map_settings" file
    u32                        objectives{};           // capture volumes and payloads
    std::vector<u32>           parent_spawn_ids;       // the declared parent's spawn points (data/modes/parent_spawns.tsv)
    std::string                parent_level;           // the level's declared parent; empty when it has none
    std::string                team_spawn_parent;      // the parent the combat checklist names, when its spawns give teams 0 and 1 a slot
    std::vector<ModeRowResult> rows;                   // every mode's rows; the validator reads the stored mode's
    std::vector<ObjectiveGap>  objective_gaps;         // in (nodeid, kind, target) order

    friend bool operator==(const ModeEvidence&, const ModeEvidence&) = default;
};

enum class SpawnTeam : u8 { Blue, Orange, Spectator, Social, Social4, Protected, Primary, Unknown };

// The first id of the team range a non-primary spawn id lies in (0, 100, 200, 300 or 400; each 16 ids long);
// nullopt for a protected id or one in no team's range.
std::optional<u32> spawn_range_start(u32 id);

// The spawn points a map its mode needs spawns for still lacks: per team, how many to add to reach the
// minimum, and whether an arena needs its primary back.
struct SpawnShortfall {
    std::map<SpawnTeam, u32> per_team;
    bool                     primary{};

    bool empty() const noexcept { return per_team.empty() && !primary; }
    friend bool operator==(const SpawnShortfall&, const SpawnShortfall&) = default;
};

// Where every actor stood when the level was imported, by nodeid: what the stock layout-derived files
// (lighting, reflections, bot navigation) were built for.
using ImportPoses = std::unordered_map<u64, Trs>;

enum class Placement : u8 { AsImported, Moved, Added };
Placement placement_of(const Actor&, const ImportPoses&);

// The document's layout against the import. Moved and added ids ascend.
struct LayoutDelta {
    std::vector<ActorId> moved;
    std::vector<ActorId> added;
    u32                  deleted{};   // import nodeids no actor holds any more
    u8 triggers() const noexcept;     // StaleTrigger bits
    bool operator==(const LayoutDelta&) const = default;
};
LayoutDelta layout_delta(const Document&, const ImportPoses&);

// What ships for lighting and reflections against the document, from the bake controller: the stock
// level's or the bound bake's fingerprints compared with the document's. Unknown until the stock set
// is read; the layout triggers stand in until then.
struct BakeDelta {
    bool                 known{};
    bool                 lighting_stale{};
    bool                 probes_stale{};
    bool                 lighting_bakes{};   // the part is on: Bake, Play and Export rebuild it
    bool                 probes_bakes{};
    std::vector<ActorId> changed;            // the bake's stale instances, ascending
    bool operator==(const BakeDelta&) const = default;
};

using CarriedRuleOf = std::function<CarriedRule(std::string_view type_name)>;   // importers::carried_rule

// The carried files the edits have made wrong, and the one warning that names them. The Issues panel
// and the export's result line both read this.
struct StaleCarried {
    const CarriedFile* file{};
    CarriedRole        role{};
};
std::vector<StaleCarried> stale_carried(const CarriedSet&, const LayoutDelta&, const BakeDelta&, const CarriedRuleOf&);
std::optional<ValidationIssue> carried_stale_issue(const CarriedSet&, const LayoutDelta&, const BakeDelta&,
                                                   const CarriedRuleOf&);

// A shape whose map0 key equals one in the same shape array of a level the game loads with this map. The
// engine merges every loaded level's shape lists array by array and stops loading with
// "Shape with nodeid '%s' already exists" on a repeated key; keys in different arrays never meet.
struct ShapeKeyClash {
    u8          shape_array{};   // 0 point, 1 line, 2 sphere, 3 box, 4 spline, 5 convex
    u64         key{};
    std::string other_level;
    bool operator==(const ShapeKeyClash&) const = default;
};

struct ValidationContext;
// The mode evidence of one document, kept per actor so an edit recounts only the actors it touched
// (persist::mode_census). Each Validator owns its own, so a validator over a copy counts that copy.
class ModeCensus {
public:
    virtual ~ModeCensus() = default;
    virtual void         add(const Actor&) = 0;
    virtual void         remove(ActorId) = 0;
    virtual ModeEvidence evidence(const ValidationContext&) const = 0;
};
using ModeCensusOf = std::function<std::unique_ptr<ModeCensus>()>;

// FROMSCRATCH_PLAN §10.5, the mode of a level with no stored mode: goals make an arena, a BalanceSettings
// list naming a "<level>_map_settings" file makes a combat map, anything else is social. The validator
// (and through it the Level Rules panel) and kit insertion (persist::level_mode) decide here.
StoredMode inferred_mode(bool has_goals, bool lists_map_settings) noexcept;

// LIGHT.* (BAKE_LIGHTS_AUTHORING §6.5-§6.6). check_lights' findings are errors, so export refuses while any stands;
// the rest are warnings and notes. The stock ceilings are the corpus's (light_ops_tests re-derives them).
inline constexpr f32         kStockMaxLightRange   = 300.f;
inline constexpr std::size_t kStockMaxLightRows    = 138;
inline constexpr std::size_t kStockMaxPointLights  = 110;
inline constexpr std::size_t kStockMaxSpotLights   = 29;
inline constexpr std::size_t kMaxLiveShadowSpots   = 16;
std::vector<ValidationIssue> light_issues(std::span<const SceneLight>);
// The material rules every export also enforces (MATERIALS_SPLITTER §7.1): finite properties, colour channels
// 0..1 on tint handles and texture tints, one texture per slot.
std::vector<ValidationIssue> material_issues(const Document&);

struct ValidationContext {
    std::string_view                                level_name;
    std::optional<std::string_view>                 parent_level_name;
    const CarriedSet*                               carried{};
    std::span<const u64>                            sound_owners;   // persist::sound_owners, sorted
    std::span<const std::string>                    not_yet_editable;   // importers::not_yet_editable
    std::span<const std::string>                    carried_unread;     // readable names of carried tables the mode checks could not read
    std::function<std::string(const Actor&)>       label;              // readable object name
    CarriedRuleOf                                   carried_rule;   // empty: VAL.CARRIED.STALE is not checked
    const ImportPoses*                              import_poses{};     // null: the level carries its scene
    BakeDelta                                       bake;
    std::span<const ShapeKeyClash>                  shape_key_clashes;
    std::span<const std::string>                    shape_keys_unread;   // co-loaded levels whose shapes were not read
    // Whether a shape id is in the map or a level the game loads with it; empty when that is not known.
    std::function<bool(u64)>                        shape_held;
    ModeCensusOf                                    mode_census;        // empty: no checklist, parent spawns or balance evidence
    // The level had spawn points when it was opened: players join it on its own, so its mode's spawn rules apply
    // even with every spawn point deleted. Stock sublevels and host sections open with none.
    bool                                            opened_with_spawns{};
    // The stock family of the level's source (mpl_arena_* is arena, ...): its mode when none is stored, so a copy
    // whose goals were deleted is still checked as an arena.
    StoredMode                                      family_mode{StoredMode::Unset};
    // The family's object rows the level met when it opened; only these apply under family_mode, so a stock host
    // that never held combat's objects (the war room) is not asked for them.
    std::span<const std::string>                    family_rows_held;
    // Requirement rows the mode waives (model::mode::waived_rows): the mode checklist skips them.
    std::vector<std::string>                        waived_rows;
    // Whether the arena wiring finds an actor (by nodeid) by name or alias (persist::named_gameplay_hosts). When
    // set, only those count as the level's goals and disc: a copy left after its source was deleted is never
    // found, and the game crashes at the round start. Empty: every goal and disc counts.
    std::function<bool(u64)>                        found_by_name;
    // Whether a model asset is one the project imported (a ResourceKind::Mesh of the Document). Empty: none is.
    std::function<bool(u64)>                        imported_mesh;
};

class Validator {
public:
    void reset(const Document&, const ValidationContext&);
    // The context changed but the document did not (the bake controller's verdict arrived).
    void refresh(const Document&, const ValidationContext&);
    // `index`, the document's live DocIndex, gives actor positions after adds and deletes; without one a delta
    // that moves actors costs a pass over every slot.
    void apply(const Document&, std::span<const SceneDelta>, const ValidationContext&, const DocIndex* index = nullptr);

    std::span<const ValidationIssue> issues() const noexcept { return issues_; }
    std::size_t errors() const noexcept { return errors_; }
    LevelMode   mode() const noexcept { return mode_; }
    const ModeEvidence& mode_evidence() const noexcept { return evidence_; }

    // Filled while a team the mode needs has no spawn point at all (VAL.SPAWN.TEAM_EMPTY): what the
    // one-click fix adds so every spawn rule passes.
    const SpawnShortfall& spawn_shortfall() const noexcept { return spawn_shortfall_; }

    // Why deleting `roots` and everything beneath them must be refused: it removes a protected spawn.
    // A team's last spawn point may go; Play and export then show VAL.SPAWN.TEAM_EMPTY with its fix.
    std::optional<std::string> delete_refusal(std::span<const ActorId> roots) const;
    // Those of `roots` that are a protected spawn or have one beneath them; the others can be deleted.
    std::vector<ActorId> kept_by_delete(std::span<const ActorId> roots) const;

    // The document's layout against the import poses the last reset was given.
    LayoutDelta layout() const;

private:
    struct SpawnFacts {
        u32       id{};
        bool      primary{};
        SpawnTeam team{SpawnTeam::Unknown};
    };
    struct ReferenceFact {
        u64              target{};   // the nodeid it names
        std::string_view role;       // reference_role(field): a static phrase or empty
    };
    struct ActorFacts {
        ActorNameHash                          nodeid{};
        std::optional<ActorId>                 parent;
        u32                                    slot{};    // index in Document::actors when last read
        std::string                            label;     // the quoted name issues use
        bool                                   nodeid_mismatch{};
        std::optional<Symbol64>                duplicate_component;
        std::vector<std::string_view>          missing_siblings;
        std::string_view              missing_siblings_owner;   // the rule's owner label
        std::vector<GameNeededComponent>       missing_needed;
        std::vector<CsNameHash>                systems;
        std::vector<ResourceId>                resource_refs;
        std::vector<ReferenceFact>             references;   // gameplay references, in gameplay_references order
        std::optional<SpawnFacts>              spawn;
        std::optional<u32>                     goal_team;
        bool                                   disc{};
        bool                                   game_disc{};              // the disc itself, not a grenade that flies like one
        std::vector<std::string>               physics_ranges;
        std::vector<std::string_view>          movable_import_missing;   // what a moving imported model lacks
        bool                                   movable_extra_body{};     // a second CPhysicsCR beside ncaPhysics
        bool                                   platform_rows{};          // read again on every move
        std::optional<RowsLeftBehind>          rows_left_behind;
        Placement                              placement{Placement::AsImported};
    };

    void rebuild_all(const Document&, const ValidationContext&);
    void add_facts(const Actor&, u32 slot, const ValidationContext&);
    void drop_facts(ActorId);
    void set_placement(u32 id, Placement);
    const Actor* actor_of(const Document&, const DocIndex*, u32 id) const;
    std::optional<std::size_t> position_of(const Document&, const DocIndex*, u32 id) const;
    void check_actor(u32 id);
    void refresh_level(const Document&, const ValidationContext&, const DocIndex*);
    void rebuild_aggregates(const Document&, const DocIndex*);
    bool add_dangling_references(const Document&, const DocIndex*);
    void take_mode_evidence(const Document&, const ValidationContext&);
    void add_mode_rules(std::map<SpawnTeam, std::vector<ActorId>>& teams);
    void add_objective_gaps();   // ObjectiveGap warnings, each selecting its actor
    bool rebuild_level(const ValidationContext&);   // the context's rules; true when they changed
    void compose();

    std::unordered_map<u32, ActorFacts>          facts_;
    std::unordered_map<u64, std::vector<u32>>    nodeid_actors_;
    std::unordered_map<u64, u32>                 system_count_;
    std::unordered_map<u32, ResourceKind>        resources_;
    std::unordered_map<u32, std::vector<u32>>    children_;
    std::unordered_map<u32, std::vector<u32>>    resource_users_;
    std::unordered_map<u64, u32>                 reference_count_;   // by target nodeid
    std::size_t                                  dangling_references_{};
    std::unordered_set<u64>                      dangling_targets_;   // referenced nodeids no actor holds
    std::unordered_map<u64, std::vector<u32>>    referrers_;          // by target nodeid, one entry per reference
    std::unordered_set<u32>                      material_inputs_;    // resources material_issues reads
    std::set<u64>                                duplicate_nodeids_;
    std::set<u32>                                spawns_, goals_, discs_, moved_, added_, cycle_reporters_;
    u32                                          deleted_{};
    ImportPoses                                  import_poses_;
    bool                                         knows_import_{};
    // Issues by section, in the order the panel lists them before the severity sort.
    std::vector<ValidationIssue>                 limits_, level_head_, level_tail_, duplicates_, references_, spawn_rules_, lights_,
                                                 materials_;
    std::map<u32, std::vector<ValidationIssue>>  object_issues_, physics_issues_;
    std::vector<ValidationIssue>                 issues_;
    std::size_t                                  errors_{};
    LevelMode                                    mode_{LevelMode::Social};
    StoredMode                                   stored_mode_{StoredMode::Unset};
    StoredMode                                   family_mode_{StoredMode::Unset};
    std::vector<std::string>                     family_rows_held_;
    bool                                         opened_with_spawns_{};
    std::function<bool(u64)>                     found_by_name_;
    SpawnShortfall                               spawn_shortfall_;
    std::vector<std::string>                     listed_kits_;   // LevelFacts::kits keys
    ModeEvidence                                 evidence_;
    bool                                         has_evidence_{};
    std::unique_ptr<ModeCensus>                  census_;
};

}  // namespace echo::model
