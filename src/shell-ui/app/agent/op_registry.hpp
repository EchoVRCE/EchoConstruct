#pragma once
// MCP_DESIGN 21.0: the ec_edit op registry, create sources and ec_read kinds. A3 owns the registries; A4-A6
// register into them with static registrars.

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/mcp/json.hpp>
#include <echo/foundation/key_text.hpp>
#include <echo/mcp/tool.hpp>

#include <ui/controller.hpp>

#include "row_source.hpp"
#include "scene_index.hpp"

namespace echo::agent {

using foundation::KeyText;
using mcp::Json;

struct OpResult {
    std::vector<KeyText>       added, changed, removed;   // handles
    std::optional<std::string> value_json;
    std::vector<std::string>   warnings;
    std::optional<u32>         resolved;   // targets a selector matched
    std::optional<f32>         residual_m;   // placement ops: the largest distance a pose moved from its anchor
};

// An agent key bound or dropped by this batch (MCP_DESIGN 8.5); it reaches the key table only on commit.
struct PendingKey {
    std::string handle;   // empty: the key is dropped
    std::string spec, object;   // the layout spec that owns the key and that spec's entry for it, as JSON
};

// The batch-local names an op can target: `as` bindings, named selectors, the selection at batch start.
struct Handles {
    std::map<std::string, OpResult, std::less<>> bound;
    std::set<std::string, std::less<>>           failed;      // `as` names of ops that failed (atomic:false)
    std::map<std::string, Json, std::less<>>     selectors;   // ec_edit `select`
    std::vector<ActorId>                         selection;   // $sel
    std::map<std::string, u32, std::less<>>      resolved;    // selector name -> objects it matched when last used
    std::map<std::string, PendingKey, std::less<>> keys;      // key edits made by this batch
};

struct OpContext {
    ui::EditorController& shell;
    ui::BatchScope&       scope;
    Handles&              handles;
    const SceneSnapshot&  before;
    bool                  dry_run{};
    // The batch-local post-state. With `deltas` (every SceneDelta since `before` was published) it advances
    // incrementally; without, it is rebuilt from the document when an op has run since the last call.
    const SceneSnapshot& current() const;
    const std::vector<model::SceneDelta>* deltas{};
    const render::LiveScene*              live{};
    mutable std::size_t                   deltas_at_{};

    // The net change since `before`, folded from each step current() takes; a staged commit publishes it.
    mutable ChangeMerge                          changes_since_before;
    mutable std::shared_ptr<const SceneSnapshot> current_;
    mutable std::size_t                          current_at_{static_cast<std::size_t>(-1)};
    std::size_t                                  ops_run{};
};

struct OpDef {
    std::string              name, signature, summary, schema_json;
    std::vector<std::string> examples;
    u32                      scopes{mcp::Edit};
    bool                     undoable{true}, batchable{true}, deletes{};
    double                   cost_ms{0.5};
    std::function<Status(const OpContext&, const Json& args)>             check;   // no side effects
    std::function<Result<OpResult>(OpContext&, const Json& resolved_args)> run;     // controller calls only (I1)
    // For an op that needs a worker's result: false makes the batch ask again next frame, with the window free meanwhile.
    // At most one short step a call; true when the arguments are wrong, so that `run` answers.
    std::function<bool(const OpContext&, const Json& resolved_args)>      ready;
};
void                    register_op(OpDef);   // a duplicate name is a startup diagnostic
std::span<const OpDef>  ops();
const OpDef*            find_op(std::string_view name);
std::vector<Diagnostic> registry_diagnostics();

// Targets: handle "a:<id>" | nodeid ("0x..." or decimal) | actor name | $ref[.added|.added[i]|.changed] | $sel |
// $<selector> | an inline selector object {"where":{...},"max":N}. Until A4's parse_where lands, `where` takes
// "name" (a glob with *) and "near" {"at":[x,y,z],"r":m}, matched against the live (batch-local) document.
Result<std::vector<std::string>> resolve_targets(const OpContext&, const Json& ids, u32 max_default = 500);
// The object handle ("a:12") an op put in its result. A keyed handle (mat:, tex:, file:, ...) names no object.
std::optional<std::string>       object_handle(const KeyText& handle);
std::vector<ActorId>             actors_of(const ui::EditorController&, std::span<const std::string> handles);
// The actors behind `handles`; E_TARGET_GONE when one was deleted earlier in the batch.
Result<std::vector<ActorId>>     live_actors(const OpContext&, std::span<const std::string> handles);
// The op with every value reference ($name.bounds[.min|.max][.x|.y|.z], $name.center[.x|.y|.z],
// $name.value.<path>) replaced by its value, read from the batch-local post-state (MCP_DESIGN 8.2).
Result<Json>                     resolve_values(const OpContext&, const Json& op);

struct CreateSource {
    std::string              key, signature, summary, schema_json;
    std::vector<std::string> examples;
    std::function<Status(const OpContext&, const Json& from)>                     check;
    std::function<Result<OpResult>(OpContext&, const Json& from, const Trs& at)> run;
};
void                       register_create_source(CreateSource);
// create's copy_of over graph node ids ("n:<graph>/<id>", one or a list from one graph): the Graph panel's Duplicate.
// `at` is the copy's top-left [x,y] on the canvas; null puts it 40 right and down, as Duplicate does. nullopt when
// `from` names no graph node, so copy_of goes on to objects.
std::optional<Result<OpResult>> copy_graph_nodes(OpContext&, const Json& from, const Json& at);
std::span<const CreateSource> create_sources();

class Bridge;
struct CollisionPieces;

struct ReadContext {
    ui::EditorController*   shell;   // null on a worker
    const SceneSnapshot&    snap;
    const mcp::CallContext& call;
    const render::LiveScene* live{};   // the viewport's scene; only on the main thread
    std::shared_ptr<const CollisionPieces> collision;   // the read kind's prefetch; null when it has none
};
struct ReadKindDef {
    std::string              kind, signature, summary, schema_json;
    std::vector<std::string> examples;
    bool                     main_thread{};
    std::function<bool(const Json& args)> main_thread_if;   // main thread only for these arguments
    double                   cost_ms{0.2};
    std::function<Result<std::string>(const ReadContext&, const Json& args)> run;
    // Run on the dispatch worker before any main-thread item; its answer goes to ReadContext::collision.
    Result<std::shared_ptr<const CollisionPieces>> (*prefetch)(Bridge&, const Json& entry) = nullptr;
};
void                         register_read_kind(ReadKindDef);
std::span<const ReadKindDef> read_kinds();
const ReadKindDef*           find_read_kind(std::string_view kind);

// Agent keys (MCP_DESIGN 8.5): key -> the object a batch bound, for the open document (one project and level, one
// open of it); opening or closing a document starts an empty table. A key resolves only to the very object it was
// bound to (its ActorId, never reused within an open, and its nodeid), so an object that later takes the same name
// never inherits the key. A key whose object is gone (deleted, or undone) does not resolve, and resolves again when
// redo brings that object back.
struct KeyEntry {
    u64         nodeid{};
    u32         actor{};
    std::string spec, object;
};
std::optional<std::string> handle_of_key(const OpContext&, std::string_view key);   // the live handle, pending edits first
const KeyEntry*            find_key(const OpContext&, std::string_view key);        // the committed entry, live or not
std::vector<std::pair<std::string, KeyEntry>> keys_of_spec(const OpContext&, std::string_view spec);
void bind_key(OpContext&, std::string key, std::string handle, std::string spec = {}, std::string object = {});
void commit_keys(const OpContext&);   // after BatchScope::commit
void clear_keys();                    // tests

// ec_edit.layout (MCP_DESIGN 8.5): the spec diffed against its keyed set, as ops for the same batch. Empty when
// the level already matches the spec.
Result<std::vector<Json>> compile_layout(const OpContext&, const Json& layout);

using GraphsCompiler = std::function<Result<std::vector<Json>>(const OpContext&, const Json& graphs)>;
void                  register_graphs_compiler(GraphsCompiler);
const GraphsCompiler& graphs_compiler();   // empty until A5 registers
// The compile verdict of each `graphs` entry's graph, per its verify (check, the default; generate; none).
using GraphsVerdicts = std::function<mcp::Json(const OpContext&, const mcp::Json& graphs)>;
void                  register_graphs_verdicts(GraphsVerdicts);
const GraphsVerdicts& graphs_verdicts();

Diagnostic agent_error(std::string code, std::string message);

inline Result<OpResult> failed(std::string code, std::string message) {
    return Result<OpResult>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

// A refusal whose fix is another tool call: the agent sends error.call's tool with its args as they are.
inline Result<OpResult> failed_call(std::string code, std::string message, std::string_view tool, Json args) {
    Diagnostic d = agent_error(std::move(code), std::move(message));
    Json       call = Json::object();
    call.set("tool", std::string(tool));
    call.set("args", std::move(args));
    d.call = call.dump();
    return Result<OpResult>(std::vector<Diagnostic>{std::move(d)});
}

template <class T>
Result<OpResult> failed_from(const Result<T>& r) {
    return Result<OpResult>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

// A controller Status as the op's outcome: Blocking fails it, anything else becomes a warning.
inline Result<OpResult> settle(const Status& status, OpResult result) {
    if (!status.ok()) return Result<OpResult>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
    for (const Diagnostic& d : status.diagnostics()) result.warnings.push_back(d.code + ": " + d.message);
    return result;
}

inline const Json& targets_of(const Json& args) { return args.find("ids") ? args["ids"] : args["id"]; }
// `delete` over graph comment ids ("gc:<id>@<graph>", the comment kind's entities; ops_graph.cpp): nullopt when `ids`
// names none, so the caller deletes objects as before. One undo step per graph.
std::optional<Result<OpResult>> delete_graph_comments(OpContext&, const Json& ids);
// `delete` over kept ruler ids ("ruler:<n>", ruler_entity.cpp): nullopt when `ids` names none. Editor view only: no undo.
std::optional<Result<OpResult>> delete_rulers(OpContext&, const Json& ids);

// The editor app's object templates (app/object_templates.*), which need the Shell this library cannot see:
// the app installs them, a headless rig installs its own. Unset, the kind sources and requirements refuse.
struct TemplateServices {
    std::function<std::optional<CsNameHash>(std::string_view name)>             find_kind;          // "Spawn point"
    std::function<Status(CsNameHash kind, const Trs& at)>                        create;             // create_from_template
    // Starts what `create` needs for this kind. False until it is read, or has failed: then `create` says why.
    std::function<bool(std::string_view name)> ready;
    std::function<std::vector<CsNameHash>(const model::Actor&, CsNameHash kind)> missing_required;   // addable ones only
    // make_object_a's own rules for turning `actor` into the kind: Blocking refusals (a kind that needs a model) and
    // a warning naming required components the editor cannot add. Empty for a component that is not a census kind.
    std::function<Status(const model::Actor&, CsNameHash kind)> kind_refusals;
    // describe's requirements line: the actor's stock kind, its required components and the ones the actor lacks.
    std::function<std::string(const model::Actor&)> requirements;
};
void                    set_template_services(TemplateServices);
const TemplateServices& template_services();

// Must-fail switch for agent_batch_tests: selectors match the state before the batch, not the batch-local one.
inline bool g_mutant_selector_on_before = false;
// Must-fail switches: skip the liveness check on $refs and handles; read value refs from the pre-batch snapshot.
inline bool g_mutant_skip_liveness      = false;
inline bool g_mutant_values_from_before = false;
inline bool g_mutant_guard_skips_resolved = false;
inline bool g_mutant_proof_guard_ignored  = false;   // guard.require_proof passes unexamined
inline bool g_mutant_reparent_cycles      = false;   // reparent skips its cycle check
inline bool g_mutant_field_range_unchecked = false;  // set_fields skips the FieldSpec min/max check
inline bool g_mutant_skip_requirements     = false;  // add_component adds the system alone
inline bool g_mutant_light_unknown_field   = false;  // light.set ignores a field it does not know
inline bool g_mutant_fields_partial_write = false;   // set_fields on a library material drops a refused rebase or socket and writes the rest
inline bool g_mutant_only_selected_everywhere = false;  // set_fields on a material with scope only_selected edits it everywhere
inline bool g_mutant_colour_source_uncached   = false;  // colour_source rows are rebuilt on every find
inline bool g_mutant_picker_choice_unchecked = false;   // set_fields takes any value on a picker row, listed or not
inline bool g_mutant_actor_model_not_written = false;   // set_fields {model} on an object reports ok and changes nothing
inline bool g_mutant_actor_model_skips_instance_rows = false;   // set_fields {model} does not see CInstanceModelCR rows
inline bool g_mutant_card_fields_only = false;   // set_fields addresses card rows only, not the rest of the codec record (EDGAPS gap 2)
inline bool g_mutant_colour_source_old_curves = false;   // a team colour is written piecewise-encoded and decoded by pow 2.2 again (audit 2 A2)
inline bool g_mutant_set_fields_echo = false;   // set_fields replies with the request again, not the stored value read back
inline bool g_mutant_event_none_zero = false;   // set_fields "" on an event field writes 0 again, not ~0 (ERRFIX-3)
inline bool g_mutant_event_field_refused = false;   // set_fields and create {trigger} refuse event fields again (E2E-1 F1)
inline bool g_mutant_light_source_drops_fields = false;   // create {light} leaves its light.set fields unset
inline bool g_mutant_kit_ignores_at = false;               // create {kit} drops the kit at the origin, not `at`
inline bool g_mutant_create_counts_nothing = false;         // create counts only objects: a script-only add is refused
inline bool g_mutant_kit_fill_all = false;                 // create {kit} without `fill` never falls back to missing_only
inline bool g_mutant_stock_ignores_at = false;             // create {stock:{kiosk}} inserts the kiosk at the origin, not `at`
inline bool g_mutant_template_kind_ignored = false;  // the spawn/trigger/teleport sources ask for no particular kind
inline bool g_mutant_mirror_reflects_pos   = false;  // rotate_180 reflects positions across the plane instead
inline bool g_mutant_mirror_no_team_swap   = false;  // swap_team leaves every copy on its source's team
inline bool g_mutant_array_off_by_one      = false;  // array places copy i at (i+1) steps
inline bool g_mutant_scatter_unseeded      = false;  // scatter ignores its seed
inline bool g_mutant_place_no_snap         = false;  // place ignores snap and on:floor
inline bool g_mutant_place_ignores_overlap = false;  // place ignores avoid_overlap
inline bool g_mutant_layout_rediffs        = false;  // layout re-emits every object even when it already matches
inline bool g_mutant_enum_unchecked        = false;  // set_fields takes any number for an Enum or Flags field
inline bool g_mutant_skip_kind_refusals    = false;  // add_component skips make_object_a's refusals
inline bool g_mutant_partial_keeps_writes  = false;  // atomic:false keeps the writes of an op that failed part-way
inline bool g_mutant_targets_keep_descendants = false;  // subtree ops also take a target whose ancestor is a target
inline bool g_mutant_keys_by_nodeid        = false;  // a key resolves to whatever object has its nodeid, and rebinds freely
inline bool g_mutant_stock_notice_silent   = false;  // an export over a stock level says nothing about it
inline bool g_mutant_stock_copy_keeps_name  = false;  // an export with stock:"copy" keeps the stock name
inline bool g_mutant_stock_copy_unmoved     = false;  // stock:"copy" renames the map but leaves the attached graphs on the old key
inline bool g_mutant_bare_event_unscoped    = false;  // OnEvent's event literal looks a bare name up as given, never as "<map>/<name>"
inline bool g_mutant_keys_not_persisted    = false;  // save and autosave write no agent keys sidecar
inline bool g_mutant_layout_anchor_stale   = false;  // layout skips re-placing an object whose anchor changed

}  // namespace echo::agent
