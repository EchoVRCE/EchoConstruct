#pragma once

// The package builder, the assemble context, and the sealed package (04 §2).
//
// ★ WHY THESE ARE DERIVED CLASSES (design defect D-12, WAVE1_REPORT.md §Defects).
//    PackageBuilder and AssembleCtx are frozen with member FUNCTIONS and no member DATA, so as
//    written neither can hold the package it is building or the document it is reading. The state
//    lives in the derived types below; every PackageBuilder and AssembleCtx in the program is one,
//    and the frozen methods recover their state with a static downcast. That keeps ONE definition of
//    each contract type in the program, which a parallel product-side redefinition would not.

#include <array>
#include <functional>
#include <string_view>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <echo/assembler/script_reach.hpp>
#include <echo/assembler/stock_files.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/document-model/document.hpp>

namespace echo {

// ★ THE LEVEL-KEYED NAMING PROBLEM (design defect D-16, WAVE1_REPORT.md §Defects).
//   Every artifact a level emits is NAMED after the level, and the level's name is the identity —
//   which `LevelToken` exposes to nobody but `PackageBuilder`. A stage therefore cannot compute the
//   name of its own output. It adds the artifact under `kSelfNamed` and asks the builder to name it,
//   which is the same "the builder is the sole sink" rule the contract already applies to identity
//   BYTES, extended to the identity-derived NAME.
//
// rad_hash never produces 0 — its seed is all-ones and the empty string hashes to the seed — so the
// placeholder cannot collide with a real name, and the integrity stage fails a package in which one
// survives. kIdentityNameSlot is unreachable as a real offset because artifact lengths are u32.
inline constexpr ResourceNameHash kSelfNamed{0};
inline constexpr u32 kIdentityNameSlot = 0xFFFFFFFFu;

// A declared identity range: the bytes of one artifact that the level identity determines.
// `identity-isolation` re-runs assemble under a second token and requires the diff to be a SUBSET of
// these, so a stage that secretly branches on identity is caught by the bytes it moves.
struct IdentityRange {
    ResourceTypeHash type{};
    ResourceNameHash name{};
    u32              offset{};
    u32              length{};
};

class BuilderState : public PackageBuilder {
public:
    struct Artifact {
        ResourceTypeHash type{};
        ResourceNameHash name{};
        SpecId           layout{};
        std::vector<u8>  bytes;
    };

    std::vector<Artifact>      artifacts;
    std::vector<IdentityRange> identity_ranges;
    std::vector<Diagnostic>    diagnostics;

    // ★ DESIGN DEFECT D-13. `Package` holds `bytes_`/`index_` privately and friends only
    //   `PackageBuilder`, so the only code in the program that may FILL a Package is a
    //   PackageBuilder member. `add` therefore has two phases: stages append to `artifacts`, then
    //   seal_package flips `sealing` and replays them in canonical index order, which is the pass
    //   that writes the Package. Readers use `Package::bytes()`.
    bool                     sealing{false};
    std::unique_ptr<Package> package;

    Artifact* find(ResourceTypeHash, ResourceNameHash) noexcept;
};

struct BakeStageInput;


// The reflection probes the exported level ships, which each static's probe word indexes.
struct ExportProbes {
    std::vector<codecs::ProbePoint> points;
    u32               count{};   // bounding-box rows: the probes the GPU record buffer holds
    std::vector<bool> own;       // per probe of the level's own table: it ships unmoved, so a static may go on naming it
};

// How the editor shows an actor (its Hierarchy label, renames included), so a refusal names what the user can find.
using ActorLabeler = std::function<std::string(const model::Actor&)>;

class CtxState : public AssembleCtx {
public:
    CtxState(const model::Document& d, BuilderState& b) noexcept : document(&d), builder(&b) {}

    const model::Document*  document;
    BuilderState*           builder;
    std::vector<Diagnostic> diagnostics;
    const BakeStageInput*   bake{};   // null: the level ships stock lighting and reflections
    std::optional<ExportProbes> probes;   // null: the export does not carry the level's probe file
    const StockFileFetch*   stock{};  // null: no game files; a material edit then refuses
    // BACKDEL2: the deleted backdrop pieces' triangles in world space; the world collision they cover leaves the level.
    std::span<const std::array<Vec3, 3>> deleted_backdrop;
    ActorLabeler actor_label;   // empty: messages name an actor by its stored name
    const ScriptReach* script_reach{};   // null: unknown, and nothing is hidden automatically
};

inline const StockFileFetch* stock_files(const AssembleCtx& ctx) noexcept {
    return static_cast<const CtxState&>(ctx).stock;
}

inline const ScriptReach* script_reach_of(const AssembleCtx& ctx) noexcept {
    return static_cast<const CtxState&>(ctx).script_reach;
}

inline std::span<const std::array<Vec3, 3>> deleted_backdrop_triangles(const AssembleCtx& ctx) noexcept {
    return static_cast<const CtxState&>(ctx).deleted_backdrop;
}

inline const ActorLabeler& actor_labeler(const AssembleCtx& ctx) noexcept {
    return static_cast<const CtxState&>(ctx).actor_label;
}

inline const std::optional<ExportProbes>& export_probes(const AssembleCtx& ctx) noexcept {
    return static_cast<const CtxState&>(ctx).probes;
}

// What the export ships for lighting: placement binds the ChartPlan and splices the irradiance block
// from it. Null when the export ships stock lighting.
inline const BakeStageInput* bake_input(const AssembleCtx& ctx) noexcept {
    return static_cast<const CtxState&>(ctx).bake;
}

// Seals the builder: sorts the artifacts into the package's canonical index order — 07 §4 pins it
// as signed-ascending by (type_hash, resource_hash), the order the engine's own ResourceIndexEntry
// table uses — and produces the one Package.
Result<Package> seal_package(BuilderState&);

// The identity ranges the stages declared while sealing the package with this content hash, empty
// once enough later packages have been sealed. `identity-isolation` needs them: it re-assembles one
// Document under a second token and requires the diff to be a SUBSET of these, so a check reads
// them from the ONE assemble path rather than from a second one built for checking. A copy, because
// sealing another package with the same hash replaces the stored ranges.
std::vector<IdentityRange> sealed_identity_ranges(u64 content_hash);

}  // namespace echo
