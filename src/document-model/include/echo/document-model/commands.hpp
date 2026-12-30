#pragma once

// The concrete command types. `03` §6 makes Command the single write path, and Wave 1 shipped the
// stack without a single command to push onto it — the harness drove the editor facade directly.
// These are the first two, and they are the ones the shell needs to turn an imported Document from
// something you can look at into something you can change.
//
// Every command carries its OWN before-image. The stack does not snapshot the document, because a
// snapshot of a 1,459-actor document per keystroke is the memory profile the previous editor died
// of; a field's previous value is 32 bytes.

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <echo/document-model/document.hpp>

namespace echo::model {

// Sets one field of one component instance, addressed the way the engine addresses it:
// (component system, actor, instance name). Coalesces on that triple plus the field, so a drag that
// emits a value per mouse-move is one undo entry.
class SetFieldCommand final : public Command {
public:
    SetFieldCommand(ActorId actor, CsNameHash system, Symbol64 instance, FieldId field,
                    FieldValue next, FieldValue previous, std::string label);

    void        apply(DocumentEditor&) override;
    void        revert(DocumentEditor&) override;
    std::string label() const override;
    CommandId   coalesce_key() const override;
    std::size_t approx_bytes() const override;

private:
    ActorId     actor_{};
    CsNameHash  system_{};   // (actor, name) is not a unique key — SR-G2-UNIQUENAME2
    Symbol64    instance_{};
    FieldId     field_{};
    FieldValue  next_;
    FieldValue  previous_;
    std::string label_;
};

// Sets one resource's BODY. `DocumentEditor::set_resource_body` is the single facade write that
// admits an aggregate, and the frozen contract states why: a mesh body is 100k vertices and
// per-field admission would be absurd. Nothing could reach it through a Command until now, so a
// body edit — the level's LOOK is one — could not undo and never reached the journal. A look field
// the user can type into but cannot undo is not "editable like any other property"; it is a fourth
// way to lose their intent.
//
// ★ IT CARRIES BOTH BODIES, exactly as SetFieldCommand carries both values, and for the same
//   reason: the stack does not snapshot the Document. A look body is 1,416 bytes, so `approx_bytes`
//   weighs them rather than reporting the size of the members that hold them.
class SetResourceBodyCommand final : public Command {
public:
    SetResourceBodyCommand(ResourceId, ModelFragment next, ModelFragment previous,
                           std::string label);

    void        apply(DocumentEditor&) override;
    void        revert(DocumentEditor&) override;
    std::string label() const override;
    CommandId   coalesce_key() const override;
    std::size_t approx_bytes() const override;

private:
    ResourceId    resource_{};
    ModelFragment next_;
    ModelFragment previous_;
    std::string   label_;
};

// Sets an actor's TRS. Separate from SetFieldCommand because a transform is a property of the Actor
// itself (`model::Actor::transform`), not of a component's field table.
class SetActorTransformCommand final : public Command {
public:
    SetActorTransformCommand(ActorId actor, const Trs& next, const Trs& previous);

    void        apply(DocumentEditor&) override;
    void        revert(DocumentEditor&) override;
    std::string label() const override;
    CommandId   coalesce_key() const override;
    std::size_t approx_bytes() const override;

private:
    ActorId actor_{};
    Trs     next_;
    Trs     previous_;
};

// ── Structural edits: add, delete, duplicate, reparent ──────────────────────────────────────────

// An actor as a structural command holds it: every component and field, so taking it out and
// putting it back is exact. Actors are named by nodeid; `id` is the id to restore it under.
struct ActorImage {
    ActorId                      id{};   // 0 until the actor has existed once
    ActorNameHash                nodeid{};
    std::string                  name;
    std::optional<ActorNameHash> parent;
    Trs                          transform;
    bool                         visible{true};
    std::vector<ComponentInstance> components;
    std::vector<ScenePropRow>      scene_rows;
    std::optional<SceneNode>       scene_node;
};

// Where the dense slot numbering lives. The actor-table slot rides on a synthetic component that
// codecs declares, so document-model takes its key as data rather than linking codecs.
struct SlotKeys {
    CsNameHash actor_system{};
    Symbol64   actor_instance{};
    FieldId    slot_field{};
};

struct FieldPatch {
    ActorNameHash actor{};
    CsNameHash    system{};
    Symbol64      instance{};
    FieldId       field{};
    FieldValue    before;
    FieldValue    after;
};

struct FieldOp {                        // structural edit of OpaqueBody::fields
    enum class Kind : u8 { Insert, Erase, Move };
    Kind                  kind{};
    u32                   index{};      // Insert: index the field takes; Erase: index it had; Move: from-index
    u32                   to{};         // Move: index after (erase at `index`, then insert at `to`)
    model::OpaqueRawField field;        // Insert/Erase: the whole field; Move: id only
};
struct FieldSplice {
    u32             field_id{};         // OpaqueRawField::id, unique per body
    u64             at{};
    std::vector<u8> erased;
    std::vector<u8> inserted;
};
struct StridedAdjust {                  // same-size u32 adds over fixed-stride rows
    u32              field_id{};
    u64              base{};            // byte offset of row 0's word
    u32              stride{};
    u32              rows{};
    std::vector<u64> marked;            // bitmap, rows bits: row r adjusted iff set
    i64              delta{};           // forward: word += delta (mod 2^32); backward: word -= delta
};
struct RowNote { u64 nodeid{}; bool added{}; };   // SI instance-row membership, forward sense

struct BodyPatch {
    ResourceKind     kind{};
    ResourceNameHash name{};
    ModelFragment    before;
    ModelFragment    after;
    bool             creates{};   // the resource is absent before: apply creates it, revert removes it
    bool             removes{};   // the resource is absent after: apply removes it, revert recreates it as `before`
    // Set by compact_body_patches: `before` and `after` are dropped and the patch is these deltas,
    // applied to the live body, which holds `before` on apply and `after` on revert.
    bool                    spliced{};
    std::vector<FieldDelta> splices;
    // Native: an exact, invertible edit of the live body (PERF_TABLES s3.4). Forward order: field ops,
    // sizes_before check, adjusts, field_splices; backward is the exact reverse. `splices` above already
    // names the compacted deltas, so the s3.4 `splices` member is `field_splices` here.
    bool                            native{};
    std::vector<FieldOp>            field_ops;
    std::vector<StridedAdjust>      adjusts;
    std::vector<FieldSplice>        field_splices;  // per field id: `at` strictly descending, ranges disjoint
    std::vector<std::pair<u32,u64>> sizes_before;   // (field id, size) after field ops, for every field adjusted/spliced
    std::vector<RowNote>            row_notes;
};

// Writes `patch` forward or back through `editor`. `doc` is the document the editor edits, read to
// find the resource by kind and name; an absent side removes or creates it.
void write_body_patch(DocumentEditor& editor, const Document& doc, const BodyPatch& patch, bool forward);

// A fixed 64-bit hash of a field's bytes; journals store it, so it never changes.
u64 field_hash(std::span<const u8> bytes) noexcept;

// The delta that rebuilds `target` from `source`.
ByteDelta byte_delta(std::span<const u8> source, std::span<const u8> target);

// The edits in place that turn `source` into `target`, in the order a native BodyPatch holds them.
std::vector<FieldSplice> field_splices(u32 field_id, std::span<const u8> source, std::span<const u8> target);

// Rewrites every patch that changes an opaque body without changing its shape into field deltas,
// so a command holds what an edit changed rather than two copies of the table. A patch that creates
// or removes its resource, changes another kind of body, or shares its resource with another patch
// keeps both bodies.
void compact_body_patches(std::vector<BodyPatch>& patches);

// Puts a set of actors into the document or takes them out, keeping both slot spaces dense.
//
// Every actor-table slot and every per-system CR row slot is the dense range [0, n): the actor
// table's u16 references index the first, and FMT.CR.SLOT refuses a gap in the second. Entering
// actors occupy the slots their images state and every other slot at or past one of them moves
// up; leaving actors free theirs and the rest close ranks. Relative order never changes, so the
// per-system live-actor run count (L-11) cannot grow from a delete, nor from a copy placed next to
// its source.
//
// The actors outside the set are renumbered in the document of the editor it is applied through;
// the command holds no reference to a document.
class ActorSetCommand final : public Command {
public:
    enum class Direction : u8 { Insert, Remove };

    ActorSetCommand(Direction, std::vector<ActorImage>, SlotKeys,
                    std::vector<FieldPatch>, std::vector<BodyPatch>, std::string label);

    void        apply(DocumentEditor&) override;
    void        revert(DocumentEditor&) override;
    std::string label() const override;
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override;

private:
    void enter(DocumentEditor&);
    void leave(DocumentEditor&);
    void patch(DocumentEditor&, bool forward);

    Direction                direction_;
    std::vector<ActorImage>  images_;
    std::vector<std::size_t> removed_at_;   // leave(): each image's list index, in removal order
    SlotKeys                 keys_;
    std::vector<FieldPatch>  fields_;
    std::vector<BodyPatch>   bodies_;
    std::string              label_;
};

// Engine parenting. Transforms are world-space, so a new parent moves nothing.
struct ParentChange {
    ActorId                actor{};
    std::optional<ActorId> before;
    std::optional<ActorId> after;
};

class ReparentCommand final : public Command {
public:
    explicit ReparentCommand(std::vector<ParentChange>);

    void        apply(DocumentEditor&) override;
    void        revert(DocumentEditor&) override;
    std::string label() const override { return "Reparent"; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override;

private:
    std::vector<ParentChange> changes_;
};

// One gesture, one undo entry: applied in order, reverted in reverse.
class CompoundCommand final : public Command {
public:
    CompoundCommand(std::vector<std::unique_ptr<Command>>, std::string label);

    void        apply(DocumentEditor&) override;
    void        revert(DocumentEditor&) override;
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override;

private:
    std::vector<std::unique_ptr<Command>> parts_;
    std::string                           label_;
};

}  // namespace echo::model
