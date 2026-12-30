#pragma once

// The assembler stages (04 §2). Every stage reads the Document through AssembleCtx and writes
// through PackageBuilder; there is no other channel, so there is nothing for a stage to branch on
// but content.

#include <memory>
#include <vector>

#include <echo/assembler/package.hpp>
#include <echo/document-model/carried.hpp>

namespace echo {

// The ordered stage list this wave implements. `assemble` runs exactly this list; the stages the
// design specifies but this wave does not build are enumerated in WAVE1_REPORT.md §6, not stubbed.
std::span<const std::unique_ptr<AssemblerStage>> wave1_stages();

// ★★★ ASSEMBLE, OR REFUSE — the entry point whose verdict cannot be thrown away.
//
//   `assemble()` returns a `Result` whose `has_value()` and `ok()` are INDEPENDENT: a stage may
//   report a Blocking diagnostic and return, leaving behind a package missing whatever that stage
//   was going to emit. SIXTEEN OF SIXTEEN call sites in this tree gated on `has_value()` and not
//   one of them called `.ok()`. So a document that made `EmitActorTable` refuse exported 40
//   artifacts instead of 41 — the 149,192-byte `CActorDataResourceWin10` silently gone — and four
//   same-build oracles reported a pass. The assembler diagnosed it correctly every time and every
//   caller discarded the diagnosis.
//
//   ★ SO THE SHAPE IS FIXED, NOT THE SIXTEEN SITES. THE INVARIANT, STATED EXACTLY: this yields a
//     Package only when every Blocking diagnostic it reports is on the known-open ledger below.
//     A caller's existing `has_value()` gate therefore means "nothing unexpected refused", and a
//     future caller cannot re-open the hole by forgetting to add a check.
//     ★ `ok()` may still be false on a returned value, because the ledgered blocker is still
//       Blocking and is still in the diagnostics — that is deliberate, and it is why the invariant
//       is written as "every Blocking is ledgered" rather than the tidier "has_value() implies
//       ok()", which would be false.
//     (The fully structural version — a `Result` that will not surrender its value until the
//     status has been read — lives in the FROZEN contract and is not this packet's to change.)
//
// Blocking codes a caller may proceed past. It is a LEDGER, empty today: ASM.CLOSURE.UNDECLARED
// left it once component-space keys were read from the registry (codecs/component_space_keys.hpp),
// and every stock level now declares what it uses. Adding a row is a deliberate act that shows up in
// review. A Blocking code that is NOT on it refuses.
std::span<const std::string_view> known_open_blockers() noexcept;

// The export stages (§4.1), in the shape this tree already runs: each reads the Document through
// the context, writes through ctx.pkg(), and refuses with a Blocking diagnostic naming what it could
// not produce, never with an empty file. The plan's `(const Project&, PackageBuilder&)` has no
// Project type to bind to; AssembleCtx is the Document, the builder and the report together.
// Collision, visibility and scripts join this list in the same shape when their packets land.
//
// Placement (X4): CGSceneResource and CGStaticInstanceResource rebuilt from the actors. The
// component copies (CTransformCR init_*, CLevelAABBCR, CBoundingSphereCR) are derived where the
// component tables are written.
void emit_placement(AssembleCtx&);
// Visibility (X6): CGVisibilityResource and COccluderMeshCR. The PVS is plan_shipped_pvs' (VISZONES 5.10): the
// stock bytes for a provably unedited level, else the zones built and encoded (VIS.BUILT; a level with no PVS of its
// own builds one from its zones alone, VZ9), else all_visible_safe
// (VIS.ALL_VISIBLE, info), which never culls wrongly. An occluder is actor-local and follows its actor at run time; a deleted actor's
// row is dropped.
void emit_visibility(AssembleCtx&);
// Carried files (X7): they need the resolved blobs, which are not part of the Document.
// `replaced`: types a bake wrote this export; their carried copies are not emitted.
void emit_carried(std::span<const model::CarriedBlob>, AssembleCtx&, std::span<const ResourceTypeHash> replaced,
                  std::span<const std::pair<u64, u64>> dropped);

// The Document's own artifacts only, under the same refusal policy. An imported level also
// ships carried files, which only `assemble_or_refuse(doc, carried)` emits.
Result<Package> assemble_document_only(const model::Document&);

// `assemble(doc)` with the named stages left out of `wave1_stages()` and every other step unchanged:
// the clean ablation an attribution A/B needs.
Result<Package> assemble_without_stages(const model::Document&, std::span<const std::string_view> skipped);

}  // namespace echo
