#pragma once

// The Document: the editor's single source of truth (03). Its type definitions are frozen in
// design/contracts/echo_contracts.hpp; what lives here are the laws that operate on them.
//
// Two of those laws are load-bearing and are stated as functions rather than as prose:
//
//   * CANONICAL ORDER (03 §2.3) is derived from CONTENT, never from insertion order. Emission reads
//     the document through the ordering views below, so an import (stock-archive order) and an
//     authoring session (creation order) emit the same bytes without the assembler knowing which it
//     is looking at. `canonical-ordering` shuffles the containers and requires identical output.
//   * G2 UNIQUENESS (03 §3): a component instance name is unique per actor, because the engine
//     binary-searches a sorted key array keyed on each record's +0x00 CSymbol64 and a duplicate is
//     not addressable. DocumentEditor::create_component cannot produce a duplicate, and validate()
//     rejects one that arrived any other way.

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::model {

// ── Canonical ordering views. These return borrowed pointers into the document; they are valid
//    until the document is mutated.
std::vector<const Actor*>    actors_in_canonical_order(const Document&);
std::vector<const Resource*> resources_in_canonical_order(const Document&);
std::vector<const ComponentInstance*> components_in_canonical_order(const Actor&);
std::vector<std::pair<FieldId, const FieldValue*>> fields_in_canonical_order(const ComponentInstance&);

// The comparators the views use, exposed because the codecs need the same key order on disk.
bool actor_order_less(const Actor&, const Actor&) noexcept;
bool component_order_less(const ComponentInstance&, const ComponentInstance&) noexcept;
bool resource_order_less(const Resource&, const Resource&) noexcept;

// ── Lookup. Linear scans are wrong at SR-SCALE-MAX (2,692 actors x ~10 components), so the model
//    ships the index rather than leaving every caller to write one.
const Actor*    find_actor(const Document&, ActorId) noexcept;
const Actor*    find_actor_by_nodeid(const Document&, ActorNameHash) noexcept;
const Resource* find_resource(const Document&, ResourceId) noexcept;
// ★ A COMPONENT INSTANCE IS ADDRESSED BY (SYSTEM, ACTOR, NAME) — SR-G2-UNIQUENAME2 [VERIFIED],
//   our notes. The engine's key table is `CSimpleKeyTable<u16, CSimpleTable,
//   SComponentID{SActor, CSymbol64}>` and there is ONE PER COMPONENT SYSTEM, so a name is unique
//   per (actor, system) and NOT per actor. Two systems on one actor may share a name, and the
//   engine depends on it: CBaseInstanceModelCS::InitBaseInstanceModelCI addresses an actor's
//   Transform, FrustumCull and OcclusionCull with ONE symbol.
const ComponentInstance* find_component(const Actor&, CsNameHash system,
                                        Symbol64 instance_name) noexcept;

// Name-only lookup. It returns the FIRST match and is correct only where the name is known unique
// on the actor across systems — which is not guaranteed. `components_named` is how a caller finds
// out; a typed call site can no longer WRITE this way at all.
const ComponentInstance* find_component(const Actor&, Symbol64 instance_name) noexcept;
std::size_t              components_named(const Actor&, Symbol64 instance_name) noexcept;

// ★★ WHERE THE AMBIGUITY REFUSAL LIVES NOW — AND WHY IT IS NOT VACUOUS.
//
//   D-28 gave `set_field` and `remove_component` a `CsNameHash`, so no typed call site can express
//   an ambiguous address any more. That is what makes the defect UNREPRESENTABLE, and it is also
//   what would make a guard on those methods unreachable — a check nothing can reach reports a
//   clean pass forever, which is the vacuous-control class this project has already been burned by.
//
//   But DATA can still express one, and legitimately: `script::Attachment {actor, component}`
//   carries exactly an (actor, name) pair because it MIRRORS A SHIPPED ON-DISK RECORD. The
//   ambiguity is the game's, not ours, and a codec type may not misdescribe its artifact. A
//   journal or project file written before the system entered the key is the same shape.
//
//   So the refusal MOVES here, to the one place an (actor, name) pair arrives from stored bytes:
//   the signature makes the defect inexpressible, and this catches what predates the change or
//   arrives by another route. Every data path that resolves a name-only address MUST come through
//   this function rather than through `find_component`'s first match.
//     ok()      — exactly one component carries the name
//     Blocking  — DM.COMPONENT.AMBIGUOUS_NAME (several systems) or DM.COMPONENT.NO_COMPONENT (none)
Result<const ComponentInstance*> resolve_named_component(const Actor&,
                                                         Symbol64 instance_name) noexcept;

// ── Validation. Every rule here is one the ENGINE enforces; a violation is Blocking, never a
//    warning, because a warned-through document produces a level the engine refuses to load.
Status validate(const Document&);

// A mesh copy notes the mesh it was made from (split_root). Once that one has left, the first copy still there takes its
// place: it notes nothing, and the other copies note it.
struct CopyOriginal {
    ResourceId                mesh{};
    std::optional<ResourceId> original;
};
// The notes to change so every copy still names a mesh of the map once the resources in `leaving` are gone.
std::vector<CopyOriginal> orphaned_copies(std::span<const Resource>, const std::unordered_set<u32>& leaving = {});
// Changes them in place; how many there were.
std::size_t adopt_orphaned_copies(std::vector<Resource>&);

// ── The type-name table (03 §3.1). A component's key is rad_hash(<CS friendly name>) taken from
//    this table and NEVER derived from a C++ class name: CShapeCS => "ncaShape",
//    CPlatformCS => "PlatformComponent". It lives in document-model rather than in the assembler
//    because the assembler may not enumerate resource kinds by name (`ceiling-not-branchable`).
struct ResourceKindInfo {
    ResourceKind     kind{};
    std::string_view type_name;      // the engine type name, without the platform suffix
    std::string_view spec_name;      // the SR- id of its LOCKED layout, empty when none is claimed
    bool             bake_input{};   // an edit to it can change the baked lighting or reflections
};
std::span<const ResourceKindInfo> resource_kind_table() noexcept;
const ResourceKindInfo* resource_kind_info(ResourceKind) noexcept;
// True for a bake input and for any kind the table does not know: a false "out of date" costs a
// bake, a false "current" ships wrong lighting.
bool is_bake_input(ResourceKind) noexcept;

// ── Equality used by `origin-equivalence` (declared in the frozen contract, defined here).
//    Structural and order-insensitive; ActorId/ResourceId are allocation artifacts and are compared
//    through the identities they stand for, never by value.

// The instance name the game gives every row of `system` whatever its owner, for the types it names by type:
// ncaPhysics on all 885 stock CPhysicsCR rows (a script's Enable Collision addresses the body by it) and ncaSound
// on every CSoundCR row (dialogue voices through it). nullopt for a type named per owner.
std::optional<Symbol64> stock_component_name(CsNameHash system);

}  // namespace echo::model
