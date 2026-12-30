#pragma once

// CommandStack — the only thing that can bind a DocumentEditor to a Document, and therefore the
// only write path into the model (03 §6). The frozen contract forward-declares it as
// DocumentEditor's sole friend and leaves its body to this module.
//
// ★ WHY THE EDITOR IS A DERIVED CLASS (design defect D-12, WAVE1_REPORT.md §Defects).
//    model::DocumentEditor is frozen with member FUNCTIONS and no member DATA, so as written it
//    cannot reach the Document it edits. Rather than fork the frozen header, or keep a side table
//    keyed on `this` — a second seat for one fact, which 03 §4.0 forbids as a matter of model
//    discipline — the state lives in CommandStack::Bound, which derives from DocumentEditor. Every
//    DocumentEditor that exists in the program is a Bound, because Bound is the only type that can
//    call the private constructor (a nested class of a friend has the friend's access), and the
//    facade's methods recover their state through CommandStack::bind().

#include <optional>
#include <chrono>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/document-model/scene_delta.hpp>

namespace echo::model {

class DocIndex;

class CommandStack {
public:
    explicit CommandStack(Document& doc);
    ~CommandStack();   // its document stops naming ids (foundation/document_names.hpp)
    // The live-stack registry holds this object's address (live_resource_generation).
    CommandStack(const CommandStack&)            = delete;
    CommandStack& operator=(const CommandStack&) = delete;

    // The editing facade. Granular writes, granular reads, no whole-document assignment: a twin
    // built by replaying N authoring operations exercises every authoring path, which is what
    // `origin-equivalence`'s command-built arm is for.
    DocumentEditor& editor() noexcept;

    // Applies the command and pushes it. A non-zero coalesce_key equal to the top group's joins
    // that group, so one undo covers a whole drag; the group is undone newest-first and redone
    // oldest-first, which is exact rather than approximate. The frozen Command has no merge()
    // hook, so grouping is the only sound reading of "equal keys merge" (WAVE1_REPORT.md §Defects).
    void apply(std::unique_ptr<Command>);

    // ★★ PUSHES A COMMAND THAT HAS ALREADY TAKEN EFFECT, and the distinction is the whole point.
    //    A reopened project's Document IS the post-edit state — it came from the snapshot, which is
    //    why loading is O(document) and not O(every edit ever made). Its history still has to reach
    //    this stack or Ctrl+Z does nothing after a reopen; applying it again would double every
    //    edit. So the command arrives already-applied and is only ever run BACKWARDS from here,
    //    which its own before-image supports.
    //    ★ Grouping is identical to `apply`; a reopen seals before each entry, because a saved
    //      entry is already one whole group and two of them may share a key.
    void push_applied(std::unique_ptr<Command>);

    // True when a command with this key would join the top group rather than start a new one.
    bool joins_open_group(CommandId key) const noexcept;
    // Ends the top group: the next command starts a new undo step whatever its key. Called when a
    // gesture ends or an edit outside this stack (a rename) lands between two equal-keyed commands.
    void seal() noexcept;

    bool undo();
    bool redo();
    // Reverts and drops the newest command while the stack holds more than `keep_depth` groups, with no redo
    // entry: a long group unwinds across frames this way. False once nothing is left above `keep_depth`.
    bool drop_last(std::size_t keep_depth);
    // Drops what redo would bring back: a gesture refused after it ran is undone, then dropped.
    void discard_redo() noexcept;
    // A stack staging edits on a copy of this stack's document hands out the ids this one will. The
    // copy's actor sets name actors by id, so a copy counting from its own highest id binds the wrong one.
    void continue_ids_from(const CommandStack& live) noexcept;
    // The same, from the stack with a live index bound to `live`; no change when none is bound. Undo does not hand
    // ids back, so after an undone add the live stack's next id is past the highest one its document holds.
    void continue_ids_from(const Document& live) noexcept;
    std::size_t undo_depth() const noexcept;
    // Commands held by the undo groups above `depth`.
    std::size_t commands_above(std::size_t depth) const noexcept {
        std::size_t n = 0;
        for (std::size_t g = depth; g < undo_.size(); ++g) n += undo_[g].size();
        return n;
    }
    std::size_t redo_depth() const noexcept;
    // An agent batch that rolls back hands the user's redo branch back exactly as it was (MCP A3b).
    using RedoBranch = std::vector<std::vector<std::unique_ptr<Command>>>;
    RedoBranch take_redo() noexcept;
    void       restore_redo(RedoBranch branch) noexcept;
    std::size_t undo_bytes() const noexcept;

    // The scene deltas every facade write made since the last call, in write order, whatever the
    // path: apply, push_applied, undo, redo or run_bulk. A batch past kMaxPendingDeltas collapses
    // to one Reset, so an import costs its consumer a rebuild rather than unbounded memory.
    std::vector<SceneDelta> take_deltas();
    static constexpr std::size_t kMaxPendingDeltas = 1u << 16;
    // Whether a write since the last call can change what an object is or looks like: any but a pose, a light, and the
    // start and end points of a moving platform, which travel with it.
    bool take_looks_changed() noexcept { return std::exchange(bound_.looks_changed, false); }

    // Runs a BulkTransaction to completion in `slice`-sized steps. Import results and bake results
    // arrive this way rather than as one multi-second apply (03 §6); the transaction still mutates
    // through the same facade, so an importer cannot install a Document wholesale either.
    void run_bulk(BulkTransaction&, std::chrono::milliseconds slice);

    // Diagnostics raised by the facade itself — a rejected duplicate component name, a write against
    // a stale id. They are Blocking: a caller that ignores them ships a document the engine cannot
    // load, so the importer and the command layer both check this before declaring success.
    std::span<const Diagnostic> diagnostics() const& noexcept;
    std::vector<Diagnostic>     diagnostics() const&& { auto d = diagnostics(); return std::vector<Diagnostic>(d.begin(), d.end()); }
    void clear_diagnostics() noexcept;

    bool edits(const Document& doc) const noexcept { return bound_.doc == &doc; }

    // Generation tokens (PERF_TABLES §3.6). Every resource write through the facade mints a fresh generation
    // for its (kind, name). A command records each key's generation before its first apply and after it;
    // undo needs `after` and redo needs `before`, so a write outside the history makes a native patch's undo
    // refuse (DM.EDIT.HISTORY_STALE) instead of misapplying. A group is checked whole before any of it runs.
    struct ResourceKey {
        ResourceKind     kind{};
        ResourceNameHash name{};
        friend bool operator==(const ResourceKey&, const ResourceKey&) = default;
    };
    struct GenLink {
        ResourceKey key;
        u64         before{};
        u64         after{};
        bool        checked{};   // a native edit wrote the key: undo and redo refuse on a broken link
    };
    u64  resource_generation(ResourceKey) const noexcept;
    u64  mint_generation() noexcept;
    // Unique to this stack in the process: generations are per stack, so a cache keyed on one names its stack too.
    u64  serial() const noexcept { return serial_; }
    // The links of a command about to arrive through push_applied (a reopen assigns them newest to oldest).
    void set_rebound_generations(const Command*, std::vector<GenLink>);

    // Verify mode: each native edit is checked to invert exactly and an Erase compares bytes. O(body) per edit
    // by design; on in the test binaries, never in the shipped editor. ECHO_VERIFY_EDITS=1 also turns it on.
    void set_verify(bool on) noexcept { bound_.verify = on; }
    bool verify() const noexcept { return bound_.verify; }

    // The row index native patches forward their row notes to, and the resource whose legacy writes make its
    // row set stale. Null until the persistence wiring binds one.
    // The SI resource whose legacy writes make the live index re-read its row set; persistence registers it.
    static void set_rows_resource(ResourceKey) noexcept;
    // The bound live index, synced to the document first; null when none is attached.
    static const DocIndex* synced_index(DocumentEditor&);
    // The document `editor` edits. Commands read their level through this when they run, so none keeps a
    // reference to the document it was authored on, which may be a staging copy gone by then.
    static const Document& document_of(const DocumentEditor& editor) noexcept { return *bind(editor).doc; }
    // Off: this stack never attaches a live index, so its commands run today's whole-document paths (the s10.2
    // reference). On by default.
    void set_live_index_enabled(bool on) noexcept { live_index_enabled_ = on; }

    void set_doc_index(DocIndex* index, ResourceKey rows_resource) noexcept {
        bound_.index = index;
        bound_.rows_resource = rows_resource;
    }

private:
    friend class DocumentEditor;

    // ★ THE ACTOR INDEX, AND WHY IT LIVES HERE. Every facade write starts by finding its actor, and
    //   `create_actor` additionally asks whether a nodeid is already taken — so a linear scan makes
    //   an import O(actors x writes). At `SR-SCALE-MAX` (2,692 actors x ~10 components x ~30 fields)
    //   that is the shape the previous editor died of, and the design says performance is part of
    //   the build rather than a later pass.
    //
    //   The index is DERIVED STATE owned by the single writer, not a second seat for a fact (03
    //   §4.0): it is rebuilt from `doc->actors`, never consulted for anything the vector does not
    //   already say. It survives tampering from outside the facade by construction rather than by a
    //   rule someone must remember — a changed actor COUNT is caught by the size check, and a
    //   REORDER is caught because every hit is validated against the row it points at before use. So
    //   a stale index costs a rebuild; it cannot produce a wrong answer.
    struct ResourceKeyHash {
        std::size_t operator()(const ResourceKey& k) const noexcept {
            return std::hash<u64>{}(static_cast<u64>(k.name) * 0x9E3779B97F4A7C15ull + static_cast<u64>(k.kind));
        }
    };

    class Bound : public DocumentEditor {
    public:
        explicit Bound(Document& d) noexcept : doc(&d) { rebuild_index(); }

        Actor*       actor_mut(ActorId) noexcept;
        const Actor* actor_by_nodeid(ActorNameHash) noexcept;
        Resource*    resource_mut(ResourceId) noexcept;
        void         reject(const char* code, std::string message, std::string subject);

        void rebuild_index() noexcept;
        void note_actor_added() noexcept;                       // the new actor is doc->actors.back()
        void note_nodeid_changed(ActorNameHash from, ActorNameHash to, ActorId) noexcept;
        void record(DeltaKind, ActorId, ResourceId = {}, LightId = {});
        SceneLight* light_mut(LightId) noexcept;
        void        touch(ResourceKind, ResourceNameHash, bool native);   // mints the key's next generation
        static bool verify_by_environment() noexcept;

        Document*               doc;
        u32                     next_actor{1};
        u32                     next_resource{1};
        u32                     next_light{1};
        std::vector<Diagnostic> diags;
        std::vector<SceneDelta> deltas;
        std::unordered_set<u32> added_in_batch;   // actors whose ActorAdded is in `deltas`
        bool                    verify{verify_by_environment()};
        bool                    looks_changed{};   // see take_looks_changed
        DocIndex*               index{};
        ResourceKey             rows_resource{};
        u64                     native_refusals{};   // native edits refused as stale, ever
        std::unordered_map<ResourceKey, u64, ResourceKeyHash> gens;
        u64                     next_gen{1};
        std::vector<GenLink>*   recording{};   // the links of a command on its first apply

    private:
        void ensure_index() noexcept;

        std::unordered_map<u32, u32> by_id_;       // ActorId  -> index into doc->actors
        std::unordered_map<u64, u32> by_nodeid_;   // nodeid   -> index into doc->actors
    };

    static Bound&       bind(DocumentEditor& e) noexcept { return static_cast<Bound&>(e); }
    static const Bound& bind(const DocumentEditor& e) noexcept {
        return static_cast<const Bound&>(e);
    }

    using Group = std::vector<std::unique_ptr<Command>>;

    Bound              bound_;
    std::vector<Group> undo_;
    std::vector<Group> redo_;
    CommandId          open_key_{0};

    void push(std::unique_ptr<Command>, std::vector<GenLink>);
    bool links_hold(const Group&, bool backward) const;
    void restore_generations(const Command&, bool applied);
    void forget(const Group&) noexcept;

    std::unordered_map<const Command*, std::vector<GenLink>> links_;
    std::unordered_map<const Command*, std::vector<GenLink>> rebound_links_;

    struct LiveIndexRelease {
        const Document* doc{};
        void operator()(DocIndex*) const noexcept;
    };
    std::unique_ptr<DocIndex, LiveIndexRelease> live_index_;
    bool                                        live_index_enabled_{true};
    u64                                         serial_{};
    void attach_index();   // builds the live index once the schema is registered
    void settle_index();   // syncs it; in verify mode, checks it against a fresh build
};

// The auto-assign half of SR-G2-UNIQUENAME (03 §3): a name derived from `base` whose rad_hash is
// not already taken on this actor. The editor REJECTS a duplicate rather than renaming behind the
// caller's back — a silently renamed instance is not addressable by the name the caller holds — so
// the UI and the importer pick a free name here first.
std::string unique_instance_name(const Actor&, CsNameHash system, std::string_view base);

// The live index of the stack bound to `doc`, synced (writes made through the editor outside a command included);
// else index_of(doc).
const DocIndex& synced_index_of(const Document& doc);
// The same live index, or null when no stack has one bound to `doc` (no fresh build).
const DocIndex* synced_live_index(const Document& doc);
// The generation of `key` held by the stack with a live index bound to `doc`, with that stack's serial; nullopt
// when none is bound. Undo and redo restore a key's generation, so equal (serial, generation) means equal bytes.
struct LiveGeneration {
    u64 stack{};
    u64 generation{};
};
std::optional<LiveGeneration> live_resource_generation(const Document&, CommandStack::ResourceKey);

// PERF_TABLES s3.11: renumbering emits one SlotsShifted per system instead of per-actor ComponentChanged. On by
// default now that every delta consumer handles SlotsShifted (P7); off restores the per-actor events.
void set_emit_slot_shifts(bool on) noexcept;
bool emit_slot_shifts() noexcept;

}  // namespace echo::model
