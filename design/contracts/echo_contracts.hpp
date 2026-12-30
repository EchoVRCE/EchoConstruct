// echo_contracts.hpp — EditorMk2 FROZEN INTERFACE CONTRACTS
// This file is the normative artifact; 14_INTERFACE_CONTRACTS.md is its commentary.
// Wave-0 exit oracle: this header + one stub TU per module compile and link (design/contracts/check.sh).
// Compiled clean with g++ 15.2.0 -std=c++20 -Wall -Wextra.
#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include <string>
#include <string_view>
#include <vector>
#include <array>
#include <map>
#include <optional>
#include <variant>
#include <span>
#include <memory>
#include <filesystem>
#include <chrono>
#include <compare>

namespace echo {

// ─────────────────────────────────────────────────────────────────────────────
// 0. foundation  (depends on: stdlib only)
// ─────────────────────────────────────────────────────────────────────────────
using u8=std::uint8_t; using u16=std::uint16_t; using u32=std::uint32_t; using u64=std::uint64_t;
using i16=std::int16_t; using i32=std::int32_t; using i64=std::int64_t; using f32=float;

// rad_hash CRC-64. LOCKED: SR-HASH-RADHASH. Thread: any. Pure.
enum class Symbol64 : u64 {};
Symbol64 rad_hash(std::string_view s) noexcept;

// The four DISJOINT hash namespaces (SR-NS-*). Distinct types: they cannot be compared or assigned.
enum class ResourceTypeHash : u64 {};   // rad_hash("<TypeName>Win10")  — manifest/bucket key
enum class CsNameHash       : u64 {};   // rad_hash("<CSFriendlyName>") — THE component key (G2)
enum class ActorNameHash    : u64 {};   // rad_hash("<actor name>")     — entity identity
enum class ResourceNameHash : u64 {};   // rad_hash("<resource name>")  — resource identity

// Signed-64 ordering primitive (SR-SORT-SIGNED64). Never open-code a sort.
bool signed64_less(u64 a, u64 b) noexcept;

// Coordinate convention: SR-AXIS-CONVENTION (Y-up, metres, D3D12 LH view basis).
struct Vec2 { f32 x{}, y{}; };
struct Vec3 { f32 x{}, y{}, z{}; };
struct Vec4 { f32 x{}, y{}, z{}, w{}; };
struct Quat { f32 x{}, y{}, z{}, w{1.f}; };
struct Trs  { Quat rot; Vec3 pos; Vec3 scale{1.f,1.f,1.f}; };
struct Aabb { Vec3 lo, hi; };
struct Obb  { Vec3 pos; Quat rot; Vec3 half; };
struct Sphere { Vec3 c; f32 r{}; };
// SGLightParams +4. The Document, the bake and the light-set fit share this one enum (BAKE_LIGHTS LS0).
enum class LightKind : u8 { Point = 0, Spot = 1, Directional = 2 };
struct Rgb { f32 r{}, g{}, b{}; bool operator==(const Rgb&) const = default; };   // linear

// ── Diagnostics. EVERY fallible operation returns Result<T>/Status. No exceptions cross a module
//    boundary; no operation silently returns a default on failure.
enum class Severity { Info, Warning, Blocking };

namespace foundation {
// The kind of object an id names (FW-HEXFIX 1.1). Here, not in id_name.hpp, because Diagnostic carries it.
enum class IdKind : u8 { Object, Actor, Model, Material, Texture, Mesh, Event, Graph, Script, Level, Layer, Asset,
                         Shaderset, Element, Pin, Sound, Prefab, Kit, Field, Rule };
// An id a worker could not name, at byte offset `at` of one text of a record; the main thread fills it (fill_names).
// `field` picks the text by the record's Field numbering; 0 is its main text, and a number it lacks reads as 0.
struct NameHole {
    u32    at;
    u64    id;
    IdKind kind;
    u8     field = 0;
    friend bool operator==(const NameHole&, const NameHole&) = default;
};
}  // namespace foundation

struct Diagnostic {
    Severity    severity{Severity::Info};
    std::string code;      // stable machine code, e.g. "ASM.CLOSURE.SIBLING_MISSING"
    std::string message;   // must name the object and the fix
    std::string subject;   // actor/resource/type this is about
    std::optional<std::string> spec_id;   // the SR-id whose law was violated, when applicable
    // FW-HEXFIX 2.2: the object as an id; readers take it before parsing `subject`. 0: no id given.
    u64 subject_id = 0;
    foundation::IdKind subject_kind = foundation::IdKind::Object;
    std::vector<foundation::NameHole> name_holes;   // offsets into the Field below; filled by foundation::fill_names
    enum Field : u8 { Message, Subject };   // NameHole::field
    // Agent refusals: the tool call that fixes it, {"tool","args"} as JSON. Protocol bytes, never named (FW-HEXFIX K).
    std::string call;
};
inline std::string& name_hole_text(Diagnostic& d, u8 field) noexcept {
    return field == Diagnostic::Subject ? d.subject : d.message;
}

class Status;
template <class T> class Result;
namespace foundation {
// In place at a result boundary, main thread only (FWR-116): every diagnostic's holes, as the record fill_names.
// A boundary calls these; it never rebuilds the result and never const_casts. No mutable view exists.
void fill_diagnostic_names(std::span<Diagnostic> diagnostics);   // P0b
void fill_names(Status& status);                                 // P0b
template <class T> void fill_names(Result<T>& result);
}  // namespace foundation

// Status = a valueless Result. (Result<void> is ill-formed: std::optional<void> does not exist.)
class Status {
public:
    Status() = default;
    explicit Status(std::vector<Diagnostic> d) : diags_(std::move(d)) {}
    // false iff any Blocking diagnostic. A Warning may never be produced by a correctness check;
    // the permitted-warning set is enumerated in 13 §5.4 and may not grow without a design change.
    bool ok() const noexcept {
        for (const auto& d : diags_) if (d.severity == Severity::Blocking) return false;
        return true;
    }
    // A temporary hands its diagnostics over by value, so `for (d : f().diagnostics())` cannot dangle (FWR-160).
    // A failed one copies rather than moves, so a moved-from Status still reports !ok() (FWR-161).
    std::span<const Diagnostic> diagnostics() const& noexcept { return diags_; }
    std::vector<Diagnostic>     diagnostics() && {
        if (ok()) return std::move(diags_);
        return diags_;
    }
    std::vector<Diagnostic>     diagnostics() const&& { return diags_; }
    void add(Diagnostic d) { diags_.push_back(std::move(d)); }
private:
    std::vector<Diagnostic> diags_;
    friend void foundation::fill_names(Status&);
};

template <class T>
class Result {
public:
    Result() = default;
    Result(T v) : value_(std::move(v)) {}
    Result(std::vector<Diagnostic> d) : diags_(std::move(d)) {}
    bool ok() const noexcept {
        for (const auto& d : diags_) if (d.severity == Severity::Blocking) return false;
        return value_.has_value();
    }
    // Same rule as Status (FWR-160): a temporary moves its value and diagnostics out rather than lend a view.
    const T&  value() const&  { return *value_; }
    T&        value() &       { return *value_; }
    T         value() &&      { return std::move(*value_); }
    T         value() const&& = delete;   // nothing to move from, and T may not copy: name the result
    bool has_value() const noexcept { return value_.has_value(); }
    std::span<const Diagnostic> diagnostics() const& noexcept { return diags_; }
    std::vector<Diagnostic>     diagnostics() && {
        if (ok()) return std::move(diags_);
        return diags_;
    }
    std::vector<Diagnostic>     diagnostics() const&& { return diags_; }
    void add(Diagnostic d) { diags_.push_back(std::move(d)); }
private:
    std::optional<T>        value_;
    std::vector<Diagnostic> diags_;
    friend void foundation::fill_names<T>(Result<T>&);
};

namespace foundation {
template <class T>
void fill_names(Result<T>& result) { fill_diagnostic_names(result.diags_); }
}  // namespace foundation

// ── Opaque id types (strong typedefs; allocation-local, not persisted as identity).
enum class ActorId    : u32 {};
enum class LightId    : u32 {};   // a Document light (BAKE_LIGHTS LS0); field_equal ignores it
enum class ResourceId : u32 {};
enum class FieldId    : u32 {};
enum class CommandId  : u64 {};
enum class SpecId     : u32 {};        // index into the registry; the string form is "SR-..."
struct SchemaVersion { u16 major{}, minor{}; };

// ── Verification declarations. FOUNDATION-LOCAL on purpose: no new module row, no layer-graph
//    change. Every other module may depend on foundation, so bakes/codecs/scripting can all use it.
//
// ★★ WHY THIS IS IN THE FROZEN CONTRACT RATHER THAN IN A SENTENCE.
//    Gate results are SUSPENDED as evidence for completion claims while the proof record is
//    forgeable, so a packet whose only exit criterion is a green gate has NO exit criterion.
//    `BakeStage::OracleDecl` already proved the right shape on the one class where the engine
//    provides no backstop at all (12 s7.5.0); the suspension makes that shape universal. It is
//    defined ONCE, here, and aliased there, so the two cannot drift apart.
namespace verify {

enum class Evidence : u8 {
    ByteRoundTrip,    // encode(decode(x)) == x over a corpus; ABSENT DECODE IS FAIL, NEVER SKIP
    Differential,     // our artifact vs an INDEPENDENT implementation of the same computation
    PhysicsProbe,     // a stimulus whose response differs between a correct and a wrong artifact
    PixelCompare,     // a rendered frame against a frame captured from the running game
    TraceCompare,     // an execution trace against the vendor artifact, on real silicon
    InEngineBinding,  // a callback the running game makes, counted against what WE emitted
};

struct ExitOracle {
    Evidence kind{};
    SpecId comparator{};         // the comparison itself -- a FULL RECORD, never a count
    SpecId ground_truth{};       // INDEPENDENT of our emitter: never our own output, and never a
                                 // self-comparison. X == X is this project's second named death.
    SpecId invariant{};          // chosen so a LEGITIMATE re-emission is not a false failure: a
                                 // re-bake permutes indices, so compare vertices, not indices.
    SpecId sensitivity_floor{};  // ESTABLISHED, not asserted: the smallest defect SHOWN caught,
                                 // and -- in the same declaration -- one it is SHOWN TO MISS.
    SpecId discrimination{};     // >=1 DEMONSTRATED catch, through the SAME emitter and the SAME
                                 // comparator against the SAME ground truth. An oracle that has
                                 // never been shown to fail is INADMISSIBLE, not merely weak.
    u32    corpus_size{};        // ★ the population it was exercised over. ZERO IS NOT A PASS:
                                 // a comparison that compared nothing is UNTESTED.
};

// ── The in-engine campaign. Launches are SLOW AND RARE, so the scarce resource is the launch
//    and everything that can be decided before it must be.

// A question asked of the RUNNING GAME.
struct Probe {
    SpecId question{};             // what it decides
    SpecId observation{};          // the callback / log / memory record it reads
    SpecId falsified_offline{};    // ★ the record of THIS probe catching a deliberate defect in the
                                   //   host harness BEFORE any launch. A probe with no such record
                                   //   cannot be admitted: spending a rare launch on an
                                   //   unfalsifiable probe returns a green that means nothing.
    bool   active{};               // a SILENT-failure class needs a probe that PROVOKES, because
                                   // "it played fine" is not evidence when nothing is checking.
};

// ★ THE PRE-COMPUTED DISCRIMINATING STIMULUS SET. Computed offline from a CORRECT artifact and a
//   DELIBERATELY WRONG one: the points at which they disagree. The launch only executes the list.
struct Stimulus    { Vec3 origin; Vec3 direction; f32 expected{}; f32 tolerance{}; };
struct StimulusSet {
    SpecId                derived_from{};
    std::vector<Stimulus> points;
    u32 wrong_variant_disagreements{};  // ZERO DISCRIMINATES NOTHING. Do not launch with it.
};

// One rung of the ladder. Each rung changes EXACTLY ONE thing from the rung below, which is how a
// single launch answers N questions without losing attribution. Rung 0 is the stock control.
struct Rung {
    SpecId             id{};
    SpecId             changed_from_previous{};
    std::vector<Probe> probes;
    bool               blocks_ladder{};   // its failure makes later rungs unattributable
};

// RAW EVIDENCE, NOT VERDICTS -- so a question nobody thought to ask can be answered from the
// recording instead of from a second launch.
struct LaunchRecord { SpecId ladder{}; SpecId raw_capture{}; u32 rungs_reached{}; };

struct LaunchLadder {
    virtual ~LaunchLadder() = default;
    virtual std::span<const Rung> rungs() const = 0;
    // Refuses while ANY probe lacks a falsification record. Admissibility is checked BEFORE the
    // launch is spent, never after.
    virtual Status admit() const = 0;
    virtual Result<LaunchRecord> run() const = 0;
};

} // namespace verify

// ─────────────────────────────────────────────────────────────────────────────
// 1. spec-registry  (depends on: foundation)
// ─────────────────────────────────────────────────────────────────────────────
namespace registry {

enum class SpecState      { UnverifiedClaim, VerifiedCandidate, Locked };
enum class ImportanceTier { Basic, Advanced, Expert };
enum class ValueKind      { U32, I32, F32, U64, Sym, Vec3, Quat, Bytes, Ref };

struct FieldDesc {
    FieldId        id{};
    std::string    name;
    ValueKind      kind{ValueKind::U32};
    u32            byte_offset{};
    ImportanceTier tier{ImportanceTier::Basic};
    SpecState      semantics{SpecState::UnverifiedClaim};  // Locked => typed widget; else raw + badge
    std::optional<SpecId> spec;
};

// The offline load-oracle's per-type input (04 §6, 12 §6).
struct SiblingRules {
    std::vector<CsNameHash> required_on_same_actor;    // L-12/L-13
    std::vector<CsNameHash> required_in_gamespace;     // L-16/L-17
    bool      requires_bounding_sphere_pool{false};    // L-19 (silent AV)
    bool      link_name_is_arr4{false};                // L-13 arr4 preservation
    SpecState coverage{SpecState::UnverifiedClaim};    // Locked => validated; else E2 burndown
};

struct TypeSchema {
    CsNameHash             cs_name{};
    ResourceTypeHash       cr_type{};
    std::vector<FieldDesc> fields;
    SiblingRules           siblings;
    SpecState              layout_state{SpecState::UnverifiedClaim};  // Locked required to import/export
};

// Lifetime: the returned reference and its spans are valid until the next registry reload; a reload
// invalidates all outstanding references (see 14 §3 — no consumer may cache across a reload).
const TypeSchema& schema(CsNameHash) ;
SpecState         state(SpecId) noexcept;

} // namespace registry

// ─────────────────────────────────────────────────────────────────────────────
// 2. document-model  (depends on: foundation, spec-registry)
//    Ownership: one Document per open project, owned by the app.
//    Thread: mutated only on the UI thread via Command; readable from jobs during a bulk phase.
// ─────────────────────────────────────────────────────────────────────────────
// Forward-declared at `echo` scope so model::LevelToken can friend it. It is IMPLEMENTED in module
// `persistence`; `assembler`, `bakes` and `codecs` may not link `persistence` (layers.txt `!forbid`),
// which is what makes token minting unreachable from the export path. See §12 for its interface.
class IdentityFactory;
// Forward-declared here so model::LevelToken can friend it. `PackageBuilder` is the SOLE SINK for a
// token's value (§5); a stage cannot read a token, only ask the builder to write one into an artifact.
class PackageBuilder;

namespace model {

struct FieldValue {
    registry::ValueKind kind{registry::ValueKind::U32};
    std::variant<u32, i32, f32, u64, Symbol64, Vec3, Quat, std::vector<u8>, ResourceId> v;
};

struct ComponentInstance {
    CsNameHash system{};        // the component key (G2 / SR-G2-CSKEY)
    // ★ UNIQUE PER (ACTOR, COMPONENT SYSTEM) -- `SR-G2-UNIQUENAME2`. AMENDED under 13 s7 after
    //   `SPIKE-G2-Rekey` REFUTED the previous law, which read "UNIQUE PER ACTOR". Freezing means
    //   stop churning, not preserve errors: a false frozen contract is what someone implements to.
    //
    //   A component instance is addressed by (component system, actor, instance name) plus a pool
    //   index. The key is `SComponentID { SActor actor; CSymbol64 name; }`, in a sorted key table
    //   OWNED BY ONE COMPONENT SYSTEM -- so two components of DIFFERENT systems on one actor MAY
    //   share a name, and `CBaseInstanceModelCS::InitBaseInstanceModelCI` REQUIRES it: it addresses
    //   an actor's Transform, FrustumCull and OcclusionCull with ONE symbol.
    //
    //   The harm the old law described is real at the corrected scope: `AddKeySorted` returns 0 and
    //   inserts nothing on an exact (actor, name) match, and its caller DISCARDS that return -- so a
    //   WITHIN-system duplicate is created in the pool, never keyed, and silently unaddressable.
    Symbol64   instance_name{};
    std::vector<std::pair<FieldId, FieldValue>> fields;   // canonical order: by FieldId
};

// ── RP-2. FIELD ACCESS FOR CONSUMERS THAT MUST NOT SEE THE REGISTRY.
//
// ★ THE RULING (14 s12). `renderer` needs `CStaticInstanceModelCR.asset` / `.transformname` -- the
//   difference between markers and real level geometry -- but `FieldId` IS a registry index, and
//   `layers.txt` denies `renderer` the `spec-registry` row. Widening that row was the obvious fix
//   and is REJECTED: `spec-registry` also carries `SpecState`, so a renderer able to reach it can
//   branch on how well we currently DECODE a type. Preview fidelity would become a function of our
//   decode progress -- an imported map rendering differently from an authored one for reasons that
//   have nothing to do with their content, which is a fork wearing a performance excuse.
//
//   So `document-model` -- which already owns the registry dependency -- resolves names, and the
//   renderer never links the registry at all. Nothing to enumerate, nothing to forbid.
//
// ★★ `FieldRef` IS OPAQUE ON PURPOSE, and this is the part that makes the rule structural rather
//    than advisory: it has NO public constructor and NO accessor, exactly like `LevelToken`. A
//    consumer cannot fabricate one from an integer, print one, or compare one to a literal -- so
//    "the renderer must never name a registry ordinal" is UNREPRESENTABLE, not merely forbidden.
class FieldRef {
public:
    FieldRef() = default;                       // the null ref; `resolve_field` never returns one
    bool is_null() const noexcept { return id_ == ~0u; }
    friend bool operator==(FieldRef a, FieldRef b) noexcept { return a.id_ == b.id_; }
private:
    explicit FieldRef(u32 id) noexcept : id_(id) {}
    u32 id_{~0u};
    friend struct FieldAccess;
};

// ★ RESOLVE ONCE, READ MANY -- and the split is where the REFUSAL law lands correctly.
//   `resolve_field` REFUSES an unknown name (never defaults, 06 s8's rule applied here), and it
//   refuses at the one moment the NAME still exists to put in the diagnostic. A per-read Result
//   would hand the consumer a failure mid-extract that it cannot act on and will therefore swallow.
struct FieldAccess {
    // Refuses: an unresolvable (system, field_name) is an error naming both, never a default value.
    static Result<FieldRef> resolve(CsNameHash system, std::string_view field_name);
    // Cannot fail: a FieldRef exists only because it resolved. Null when the instance omits it.
    static const FieldValue* read(const ComponentInstance&, FieldRef) noexcept;
};

// ── FROMSCRATCH SEAMS-1, amended under 13 s7.
// A scene prop row the level's CGSceneResource holds FOR this actor (a gun's visual, K-8). It is stored
// on the actor so that delete, undo and duplicate move it with the actor. codecs::emit_scene writes the
// owner nodeid and the pose from the actor at emit time, so the stored bytes never hold a stale one.
// Settable as one value, like a resource body: the row is undecoded bytes, there are no fields to author.
struct ScenePropRow {
    u32                table{};          // which scene table the row belongs to (codecs/scene_emit.hpp)
    std::vector<u8>    bytes;            // the row as stored; the owner and pose fields are zero
    u32                owner_offset{};   // byte offset of the owner nodeid inside `bytes`
    std::optional<u32> pose_offset;      // byte offset of the pose written from the actor, if the row has one
};

// ── FROMSCRATCH SEAMS-1b (FROMSCRATCH_PLAN §4.2a), amended under 13 s7.
// The scene node graph is REBUILT from these at every emit (SG-REBUILD), so an actor's node data travels
// with the actor through delete, undo, duplicate and kit insertion. Settable as one value, like scene_rows.
// A shape node (types 6-10) and its entries in the three shape stores.
struct SceneShape {
    u64             key{};                // node key == SShapeLists map0 key == +872 key == CGameLevelResource key
    u64             map1_key{};           // SShapeLists map1 symbol, copied (identical across levels)
    u32             node_type{};          // table_u32_b: 6 spline, 7 point, 8 line, 9 sphere, 10 box
    u64             names{};              // the node's `names` symbol, copied
    std::vector<u8> geometry;             // the SShapeLists row of its kind, WORLD space at SceneNode::ref_pose
    std::vector<u8> shape_list_entry;     // its +872 entry in codecs/shape_list_entry.hpp's byte form (SHP-872); empty = none yet
    std::optional<u32> map1_position;     // its row's position in its source map1 (the donor's for a transplant): orders
                                          // shapes that share map1_key, an order the engine wrote and nothing derives
};
// The actor's type-0 node and its +816 row. Present iff the actor is in the scene block.
struct SceneNode {
    u64                     names{};      // the type-0 node's `names` symbol
    u64                     w0{}, w8{};   // +816 words copied from the source row; 836 stock words use all 64 bits
    u32                     w52{};
    bool                    has_w48{};    // the row carries a PVS category-4 index (value by rule G4)
    // The imported value, carried verbatim on a level that keeps its PVS. EMPTY when the row did not come
    // from this level's own import (a kit transplant, a duplicate): G4 then appends a new index
    // stock_count + j and opens its bits. Never -1 (QueryActorVis has no sentinel).
    std::optional<u32>      w48_stock;
    Trs                     ref_pose;     // the actor's world pose when `shapes` geometry was captured
    std::vector<SceneShape> shapes;       // child shape nodes in source child order; empty for imports until G6
    // How many shapes the node's source owned when they were lifted into `shapes` (a kit member's donor); 0 = no
    // record. Export holds the node to it (SCN.CHECK.SHAPE_OWNER), so shapes lost after the lift refuse export.
    u32                     owned_shapes{};
};

struct Actor {
    ActorId                id{};
    std::string            name;      // rad_hash(name) == nodeid
    ActorNameHash          nodeid{};
    std::optional<ActorId> parent;
    Trs                    transform;
    bool                   visible{true};
    std::vector<ComponentInstance> components;   // canonical order: by (system, instance_name)
    std::vector<ScenePropRow>      scene_rows;   // Empty for almost every actor
    std::optional<SceneNode>       scene_node;   // Present iff in the scene block
};

// ── Identity. ★ THE ASSEMBLER NEVER SEES A LEVEL NAME (04 §5, ruling R5).
//
//    The defect this closes: a mandatory `std::string name` carrying "mpl_arena_a" is a PERFECT
//    origin oracle. `origin-equivalence` cannot see a fork keyed on it, because all three of its arms
//    are required to be field_equal and therefore all carry the same name and take the same branch.
//    Removing the *string* alone is not enough either — rad_hash("mpl_arena_a") is equally
//    identifying, and the audit's staged exploit branched on the HASH, not the name. So the capability
//    is removed rather than policed (P3):
//
//    LevelToken is opaque. It has NO public constructor from an integer or a string, so a comparand
//    cannot be built inside the export path: `if (id.self == LevelToken{0x576ED3F8428EBC4B})` does
//    not compile. It exposes NO ACCESSOR AT ALL: the sole SINK is `PackageBuilder::write_identity`,
//    which writes the identity into an output field and records the byte range while doing so. Tokens
//    are minted exclusively by `IdentityFactory` (module `persistence`), which `assembler`, `bakes`
//    and `codecs` may not link against (layers.txt `!forbid`), so the mint is unreachable from the
//    export path. The human-readable level name lives in ProjectSettings (§8), never in the Document.
//    (`bit_cast`/`memcpy`/`memcmp` over the storage remain possible — defence in depth is
//    `no-identity-literals`; the GUARANTEE is `identity-isolation`'s exhaustive sweep. See §1 below.)
//
//    Two gates finish the job, because unrepresentability alone can be walked around with memcmp:
//      `no-identity-literals` (syntactic) — no stock level-name string, no 64-bit literal equal to
//          rad_hash(n) for any n in SR-MAP-ROSTER, and no symbol-pool lookup, in the export path.
//      `identity-isolation` (semantic)    — assemble the SAME Document under two different tokens;
//          the two packages must differ ONLY inside the byte ranges the stages declare via
//          AssemblerStage::identity_fields(). A stock-hash-keyed fast path diverges outside them.
//
//    `parent` is a TOKEN too, resolved through an arbitrary-depth TREE (depth is DATA):
//      gauss_section02 -> gauss -> war_room -> r14_glb_global_mp -> r14_glb_global_root   (4 hops)
//      mpl_arena_a                          -> r14_glb_global_mp -> r14_glb_global_root   (2 hops)
//    The closure validator unions every ancestor's declared component systems.
// ★ REVISION NOTE — the previous version of this class was DEFEATED, with a compiling exploit.
//   It offered `ResourceNameHash emit() const` and claimed "there is no accessor that yields a
//   comparable integer". `ResourceNameHash` is `enum class ResourceNameHash : u64 {}`, and a scoped
//   enumeration converts to its underlying type by an explicit static_cast — legal C++, no friend,
//   no private access, no literal token:
//
//       const u64 v = static_cast<u64>(id.self.emit());          // compiles, g++ AND MSVC
//       constexpr u64 K = rad_hash("mpl_arena_a") ^ 1;
//       bool flagship(const LevelIdentity& id) { return (v ^ K) < 16u; }   // selects exactly 1 of 32
//
//   The masked-neighbourhood form matches none of `no-identity-literals`' pattern classes, because
//   K is not equal to rad_hash(n) for ANY n in the roster. **Chasing literal patterns is a losing
//   game — an adversary can always obfuscate a comparison.** So the value is removed from reach
//   entirely, and the *guarantee* moves to the differential gate (see LevelIdentity below).
//
//   `emit()` IS DELETED. The type exposes NO ACCESSOR: the only code that can see a token's value is
//   `PackageBuilder`, friended so it can write the identity into emitted bytes — and it records the
//   byte range while doing so, which is what `identity-isolation` diffs against.
//   STATED PRECISELY, because the absolutist form is false: `std::bit_cast`/`std::memcpy` over the
//   storage, and `memcmp` for an ordering, still compile (verified on g++ AND MSVC). Those are named
//   by `no-identity-literals`' `token-to-integer-conversion` / `memcmp-on-token` classes, which is
//   DEFENCE IN DEPTH. The GUARANTEE is `identity-isolation`'s exhaustive 32-token sweep, which is
//   indifferent to how the value was obtained.
class LevelToken {
public:
    LevelToken() = default;                                   // the null token (root has no parent)
    bool is_null()  const noexcept { return h_ == 0; }
    // Equality is permitted ONLY between two tokens already in hand (e.g. self vs a parent link);
    // it cannot be used against a literal because a literal token cannot be constructed here, and a
    // branch on `self == parent` is itself sampled by identity-isolation's full-roster sweep.
    friend bool operator==(const LevelToken& a, const LevelToken& b) noexcept { return a.h_ == b.h_; }
    friend bool operator!=(const LevelToken& a, const LevelToken& b) noexcept { return a.h_ != b.h_; }
private:
    friend class ::echo::IdentityFactory;                     // the sole MINT, in `persistence`
    friend class ::echo::PackageBuilder;                      // the sole SINK, in `assembler`
    explicit LevelToken(u64 h) noexcept : h_(h) {}
    u64 value() const noexcept { return h_; }                 // private: only the sink may call it
    u64 h_{0};
};

struct LevelIdentity {
    LevelToken self;      // == rad_hash(the project's level name), minted once in `persistence`
    LevelToken parent;    // null only for r14_glb_global_root
};
// ★ WHERE THE GUARANTEE ACTUALLY LIVES (04 §5.1). Unrepresentability is defence in depth; the
//   guarantee is `identity-isolation`, and its previous scope was the defect that let a fork ship:
//       old: "SR-MAP-ROSTER x {a non-stock token, a DIFFERENT stock token}"
//   The Document's OWN token was never substituted in — so a predicate keyed on arena_a's real hash
//   was never sampled while arena_a's Document was under test, and both anti-fork gates went green
//   (`origin-equivalence` is blind by construction, since its three arms must be field_equal and
//   therefore all carry the real token). The fork was not hiding inside a declared range; it was
//   outside every range AND outside the sample.
//       now: every map x THE FULL 32-TOKEN ROSTER, including its own, plus a minted non-stock token.
//   A 2-sample test over a space the attacker knows in advance is not an oracle.

// ── Resource bodies. Every alternative is a COMPLETE type: std::variant requires it, and the
//    Wave-0 oracle compiles this file.
struct MeshSubmesh { u32 first_index{}, index_count{}; ResourceId material{}; };
// FWR-45: a level of detail past the body's own. `mesh` is the band's own Mesh resource, drawn from from_m to to_m
// metres; the body itself draws from 0 to the first band's from_m, and each band starts where the one before it ends.
// near_hash: codecs::lod_near_hash of the near geometry the band was made for. Any other value means that geometry
// was edited since (a cut, Keep both, a vertex edit), so the export draws the mesh without its bands, or refuses when
// the near level is split into rows the edit did not reach.
// near_submesh: per submesh of the band's mesh, the near submesh whose material it draws, so a material edit on the
// near mesh reaches every level; kBandOwnMaterial keeps the band's own.
inline constexpr u32 kBandOwnMaterial = 0xFFFFFFFFu;
struct MeshLodBand { ResourceId mesh{}; f32 from_m{}; f32 to_m{}; u64 near_hash{}; std::vector<u32> near_submesh{}; };
struct MeshBody {
    std::vector<Vec3> positions;
    std::vector<Vec3> normals;
    std::vector<Vec4> tangents;       // .w must be +1 (SR-MESH-TANGENT-W) or the mesh renders black
    std::vector<Vec2> uv0;
    std::vector<Vec2> uv1_lightmap;   // count must equal position count, or the engine blacks out
    std::vector<u32>  colors_rgba8;
    std::vector<u32>  indices;
    std::vector<MeshSubmesh> submeshes;
    // Lineage of a per-prop copy or a split (MATERIALS_SPLITTER R2-3): the root import mesh it came from,
    // and whether triangles were removed from it.
    std::optional<ResourceId> split_root;
    bool                      geometry_cut{};
    // The rows past the body's own, in row order. Bands from 0 m lead and are more rows of the body's own level (an
    // object split past 65,535 vertices); bands with equal distances are rows of one level. Empty: one band, always drawn.
    std::vector<MeshLodBand>  lod_tiers;
};

struct TextureBinding { Symbol64 input_name{}; ResourceId texture{}; };   // bind BY NAME (D-8)

// ── MATERIALS_SPLITTER §5.1 with audit R2-3 and R2-4. Frozen for the milestone-1 packets.
struct MaterialParam {
    Symbol64             name{};    // rad_hash of the cbuffer path ("layer0.basecolor.tint", "emissivescale", ...)
    u8                   count{};   // 1..4 == handle size / 4
    std::array<f32, 4>   value{};   // LINEAR
    bool operator==(const MaterialParam&) const = default;
};
// Recolour: out.rgb = luminance(base.rgb) * tint * k, k keeping the base's mean luminance; the default when the
// base's mean saturation exceeds 0.25. Multiply: out.rgb = base.rgb * tint. HueShift: texels whose hue lies in
// [from_lo, from_hi] take hue `to` and saturation x sat_scale, keeping their luminance; the weight falls to 0 over
// `feather` degrees outside the range and towards zero saturation, so white and grey stay put. All copy alpha.
enum class TintMode : u8 { Multiply = 0, Recolour = 1, HueShift = 2 };
struct HueShift {
    f32 from_lo{}, from_hi{}, to{};   // degrees in [0, 360); from_lo > from_hi wraps through red
    f32 sat_scale{1.f};               // 0..4
    f32 feather{};                    // degrees, 0..180
    bool operator==(const HueShift&) const = default;
};
// A colour applied to one bound map (route 2). The tinted map is a separate authored TextureBody (named in
// `textures`), regenerated from the BASE map whenever the tint changes: never a tint of a tint. The base is the
// material's binding for the input, else the shaderset element's default texture (R2-4).
struct TextureTint {
    Symbol64           input{};          // the shader input whose map is tinted
    Symbol64           base_texture{};   // the stock texture key it was made from
    std::array<u8, 32> base_sha{};       // sha256(header || gpu) of that base; TEX.TINT.STALE_BASE compares it
    Rgb                tint{};           // LINEAR multiplier, channels 0..1
    TintMode           mode{TintMode::Multiply};
    HueShift           hue{};            // HueShift only; `tint` then holds the picked colour, whose hue is `to`
    bool operator==(const TextureTint&) const = default;
};
// A stock material changed. Resource.name = the stock key (everywhere; ships as an override alias, F7) or a
// new map-scoped key (a copy; ships as an add).
struct MaterialEditBody {
    Symbol64                                    base{};
    std::array<u8, 32>                          base_sha{};
    std::vector<MaterialParam>                  params;          // sorted (signed), unique
    std::vector<TextureBinding>                 textures;        // input -> Document texture (imported, or a tinted copy)
    std::vector<std::pair<Symbol64, Symbol64>>  stock_textures;  // input -> stock texture key
    std::vector<TextureTint>                    texture_tints;   // sorted by input, unique; each input also in `textures`
    std::optional<f32>                          bake_light_output;  // bake emission x the solver's; the drawn glow is unchanged
    std::optional<std::string>                  label;   // set (even "") = a custom material (F11); nullopt = a stock edit or
                                                         // a per-prop copy. Never exported: the game has no display name.
};
struct KeptRange { u32 first{}, count{}; bool operator==(const KeptRange&) const = default; };
// A box cut (BOXCUT): the near tier minus everything inside `box` (model space), the cut ends closed where the cut
// crosses the surface in closed loops (`caps`).
struct ModelCut { Obb box; bool caps{true}; };
// One detail level the user set (Q6): drawn between `from` and `to` metres, with `ratio` of the near level's triangles.
struct ModelLodBand { f32 from{}, to{}, ratio{1.0f}; };
// A stock model changed. Resource.name = a new map-scoped CGInstancedModelResource key.
struct ModelEditBody {
    Symbol64                                    base{};          // the ROOT stock model; never another ModelEdit
    std::array<u8, 32>                          base_sha{};      // sha256(header || gpu)
    std::vector<std::vector<KeptRange>>         kept;            // per near-tier row; EMPTY OUTER = every triangle
    std::vector<std::pair<Symbol64, Symbol64>>  materials;       // material_names entry -> replacement; sorted, unique
    std::vector<std::pair<u32, u32>>            colour0_map;     // COLOR0 rgba8 from -> to (rgb replaced, alpha kept); sorted, unique
    std::vector<ModelCut>                       cuts;            // applied in order, after `kept`
    std::vector<ModelLodBand>                   lod_bands;       // near to far; EMPTY = the stock levels
};

// A keyed material socket or map binding (row 72, FWR-135): a game handle (Param), a shader input or a project image
// (Tex), a game map (Map). Curated sockets keep their names. Data only: its text form, parse and order live in
// document-model's socket_id.hpp.
enum class SocketKeyKind : u8 { Param, Tex, Map };
struct SocketId {
    SocketKeyKind kind{};
    u64           value{};
    friend auto operator<=>(const SocketId&, const SocketId&) = default;
};
// A socket the user changed on a body: a keyed socket, or a name ("colour", "base", "pass"). Only edited_socket(text)
// makes a name, and only from text that is not a key's exact form, so one socket has one value.
class EditedSocket {
public:
    EditedSocket() = default;   // the empty name
    explicit EditedSocket(SocketId key) noexcept : key_(key) {}

    const std::optional<SocketId>& key() const noexcept { return key_; }
    const std::string&             name() const noexcept { return name_; }   // empty for a keyed socket

    friend bool operator==(const EditedSocket&, const EditedSocket&) = default;
    friend bool operator==(const EditedSocket& s, std::string_view name) noexcept { return !s.key_ && s.name_ == name; }

private:
    friend EditedSocket edited_socket(std::string_view text);   // document-model's socket_id.cpp

    std::string             name_;
    std::optional<SocketId> key_;
};

// Whose look a body draws (MATERIALS v2.1 N1): its own values (an import) or its row's stock look (a conversion).
// Set when the body is created and never by an edit, so erasing a value cannot bring the row's tint back.
enum class BodyLook : u8 { OwnLook, StockLook };
struct MaterialBody {
    u16  blendmode{};                 // pass-independent
    u16  mattype{};                   // the pass selector
    u32  flags{};                     // bit0 double-sided, bit9 (0x200) enables the override map
    Vec4 bakecolor{};
    ResourceId shaderset{};
    std::vector<TextureBinding> bindings;
    std::vector<std::pair<Symbol64, f32>> scalar_params;
    std::vector<MaterialParam> params;   // applied last over the family blob; never basecolor.tint (bakecolor owns it)
    // Route 4 (R2-3): the stock material this body was converted from. The solver's emissive scale is looked up
    // by bake_material_key(converted_from, binding), whatever this body's own key.
    std::optional<Symbol64> converted_from;
    std::array<u8, 32>      converted_from_sha{};
    // Input -> stock texture key: the stock maps a conversion keeps (route 4), which no Document texture names.
    // One per input; an input also bound in `bindings` is refused (MAT.TEXTURE.TWICE).
    std::vector<std::pair<Symbol64, Symbol64>> stock_textures;
    std::optional<std::string> label;         // the project's name for it; never exported (the game has no display name)
    std::vector<EditedSocket>  user_edited;   // sockets, plus "base"/"pass", the user changed here; sorted, unique (FWR-129)
    BodyLook                   look{BodyLook::OwnLook};
};
// The look of a body saved before `look` existed: the rule author_material applied then.
inline BodyLook legacy_body_look(const MaterialBody& b) {
    return b.converted_from || (b.bindings.empty() && b.stock_textures.empty() && b.scalar_params.empty()) ? BodyLook::StockLook
                                                                                                          : BodyLook::OwnLook;
}

struct TextureMip { u32 width{}, height{}; std::vector<u8> blocks; };
struct TextureBody {
    u32  dxgi_format{};               // sRGB is a FORMAT CODE, not a flag
    bool streaming_disabled{false};
    std::vector<TextureMip> mips;     // smallest-mip-first on disk
};

struct ShaderStage { Symbol64 name{}; std::vector<u8> bytecode; };  // compiled leaf; see 04 §4.2
struct ShaderSetBody {
    std::array<ShaderStage, 5> stages;                    // VS HS DS GS PS
    std::vector<std::pair<Symbol64, Symbol64>> inputs;    // CTable<SShaderInputData>: name -> texture
    u32 gpu_companion_size{};                             // must equal head+56 (verified 3692/3692)
};

struct SoundBankBody   { Symbol64 bank_name{}; std::vector<u8> payload; };   // encoded leaf
struct SoundEventBody  { Symbol64 event_name{}; ResourceId bank{}; };
struct FontBody        { Symbol64 font_name{}; std::vector<u8> payload; };
struct LanguageTableBody { std::vector<std::pair<Symbol64, std::string>> strings; };

struct ScriptGraphBody;   // defined below (§7) — held by pointer here to keep the variant complete

struct UICanvasBody    { std::vector<u8> raw; SpecId layout{}; };   // layout-LOCKED, semantics open
struct ParticleBody    { std::vector<u8> raw; SpecId layout{}; };

namespace particle {
enum class ParamType : u8 { Real = 0, Real2 = 1, Real3 = 2, Real4 = 3, Unknown = 255 };
// One 32 B SGParticleEffectParam: name sym @0, type u32 @8, value f32[4] @12, pad u32 @28.
struct EffectParam {
    Symbol64             name{};
    ParamType            type{ParamType::Unknown};
    u32                  raw_type{};   // the stored word; kept byte-exact when the type is Unknown
    std::array<f32, 4>   v{};
    u32                  pad{};
    bool operator==(const EffectParam&) const = default;
};
}  // namespace particle

// PARTICLES Â§3.7: a stock particle effect forked under a new map-scoped key (Resource.name), patched same-size.
inline constexpr u32 kEffectTableUnlocated = ~u32{0};
struct EffectEmitterRef {
    Symbol64 effect{};
    u32      emitter{};
    bool operator==(const EffectEmitterRef&) const = default;
};
struct ParticleEffectEditBody {
    Symbol64                                 base{};       // stock effect (A1); for A2 the first emitter's effect
    std::array<u8, 32>                       base_sha{};   // sha256(cpu || gpu) of base
    // The catalog's located data start of D1..D4 in base, taken when the fork was made (base_sha pins the bytes it
    // was located in); kEffectTableUnlocated = the table had no unique validating window.
    std::array<u32, 4>                       located{kEffectTableUnlocated, kEffectTableUnlocated, kEffectTableUnlocated, kEffectTableUnlocated};
    std::vector<std::pair<u32, Symbol64>>    textures;     // D2 row index -> stock texture or Document texture key; sorted, unique
    std::vector<std::pair<u32, Symbol64>>    graphs;       // D1 row index -> stock graph; same reflected layout only
    std::vector<particle::EffectParam>       defaults;     // D4 rows by name; existing names only (same size)
    std::vector<EffectEmitterRef>            emitters;     // A2: empty = base's own emitters
    std::optional<std::string>               label;        // display only, never exported
    bool operator==(const ParticleEffectEditBody&) const = default;
};
struct SkeletonBody    { std::vector<u8> raw; SpecId layout{}; };
struct AnimSetBody     { std::vector<u8> raw; SpecId layout{}; };

struct ProbePlacement  { Obb bounds; Sphere influence; u32 probe_index{}; };
struct ProbeSetBody    { std::vector<ProbePlacement> placements; };   // cubes are BAKED, not stored

struct IrradianceVolume { Obb bounds; u32 primarylighttype{2}; };    // ==2 is what binds real GI
struct LightParams      { u32 flags{}; u32 type{}; Vec3 pos; Vec3 color; f32 intensity{}; f32 range{}; };
struct LightingIntentBody {
    std::vector<IrradianceVolume> volumes;      // >=1 enclosing volume or GI binds a 1x1 black texture
    std::vector<LightParams>      lights;
    u32 atlas_size{1024};
    u32 bounces{2};
};

struct CollisionIntentBody {
    ResourceId source_mesh{};
    u32  flags_word{};            // channel/profile — AUTHORED, not hardcoded
    bool walkable{true};
};

// SSVOVolumeCD::SProperties — the REAL field set.
struct NavIntentBody {
    Aabb   boundingbox{};             // the volume
    Aabb   svoboundingbox{};          // the baked cube (arena: 120 m)
    Sphere seedpoint{};               // flood-fill origin for reachability — REQUIRED
    u32    numlayers{6};              // 120 m / 2^6 = 1.875 m leaf
    f32    resolution{};              // used only when UseResolution is set
    bool   use_resolution{false};
    std::vector<Obb> exclusionvolumes;
    std::vector<Obb> blockingvolumes;
};

struct PostProcessBody { std::vector<u8> raw; SpecId layout{}; };   // CGFSEffects — per-level
struct OpaqueRawField  { FieldId id{}; registry::ValueKind kind{}; std::vector<u8> bytes; };
// OpaqueBody is NOT passthrough: its byte LAYOUT is LOCKED and it round-trips; only field SEMANTICS
// are unproven. Illegal for a type whose layout is not LOCKED (that is a tracked gap — 04 §4.2).
struct OpaqueBody      { SpecId layout{}; std::vector<OpaqueRawField> fields; };

// Rebuilds one byte string from another: each op copies `length` bytes of the source from `from`, or,
// when `from` is kDeltaLiteral, takes the next `length` bytes of `literals`. Copies may come from
// anywhere in the source, so rows that move cost nothing.
inline constexpr u64 kDeltaLiteral = ~u64{0};
struct DeltaOp   { u64 from{}; u64 length{}; };
struct ByteDelta { std::vector<DeltaOp> ops; std::vector<u8> literals; };

// An opaque field edit as two deltas, old to new and new to old, so it never holds either whole field.
// The hashes (model::field_hash) of both sides let an apply refuse a field it was not recorded on.
struct FieldDelta {
    u32         field{};
    std::size_t before_size{};
    std::size_t after_size{};
    u64         before_hash{};
    u64         after_hash{};
    ByteDelta   forward;
    ByteDelta   backward;
};

using ModelFragment = std::variant<
    MeshBody, MaterialBody, TextureBody, ShaderSetBody, SoundBankBody, SoundEventBody,
    FontBody, LanguageTableBody, std::shared_ptr<ScriptGraphBody>, UICanvasBody, ParticleBody,
    SkeletonBody, AnimSetBody, ProbeSetBody, LightingIntentBody, CollisionIntentBody,
    NavIntentBody, PostProcessBody, OpaqueBody, MaterialEditBody, ModelEditBody, ParticleEffectEditBody>;

enum class ResourceKind {
    Mesh, Material, Texture, ShaderSet, SoundBank, SoundEvent, Font, LanguageTable,
    ScriptGraph, UICanvas, ParticleEffect, Skeleton, AnimSet, ReflectionProbeSet,
    LightingIntent, CollisionIntent, NavIntent, PostProcessSettings, Opaque,
    MaterialEdit, ModelEdit, ParticleEffectEdit   // appended: a kind is persisted as its ordinal
};

struct Resource {
    ResourceId       id{};
    ResourceKind     kind{ResourceKind::Mesh};
    ResourceNameHash name{};   // authored identity — never content-hash, never edit-state
    ModelFragment    body;
};

// CDN E5: a resource Duplicate asset made from a stock asset. The export ships it as a recipe over the player's own
// copy of (stock_type, stock_name), or as the map's own bytes once no stock block is left in it, never as game bytes
// (CDN_DESIGN 5.4). Editor-only project data; only persist::author_duplicate_asset writes it.
struct DerivedMark {
    ResourceKind       kind{ResourceKind::Mesh};
    ResourceNameHash   name{};   // the map-owned name the duplicate lives under
    u64                stock_type{}, stock_name{};
    std::array<u8, 32> stock_sha256{};   // of the stock source's bytes on the install that duplicated it
    bool operator==(const DerivedMark&) const = default;
};

// FW: content an FW gated offer made. Editor-only project data: no map field carries it, nothing exports it. Only
// persist::author_set_feature_origins writes it (persist::carried_origins, feature_origins.hpp, only computes rows for
// it), and the snapshot reader restores it.
struct FeatureOrigin {
    // rev 6, K2: ModeGraph is a mode graph that Build made from a part that is not yet checked (3.12).
    enum class Subject : u8 { Actor, Resource, ModeGraph };
    Subject     subject{Subject::Actor};
    u64         key{};      // Actor: its nodeid (ActorNameHash bits); Resource: the resource's name hash;
                            // ModeGraph: fnv1a of the graph's name (stable across Save As; `graph` holds the name)
    std::string gate;       // a features.tsv key (inc/feature_keys.hpp) or "volume:<volume kind key>"
    std::string graph;      // the graph the offer made and attached (Scripted and Path volume kinds); empty: none
    u64         group{};    // one placement's members share it (a push path's zones, one tube's moved members); 0: alone
    u32         index{};    // place in the group (push path: segment number from 0)
    bool        carry{true};   // rev 4, H6: a copy of the actor carries this record; the writer sets it from
                               // evidence::carries(gate). Default true (fail closed: a copy stays a use)
    bool operator==(const FeatureOrigin&) const = default;
};

// ── Gamemode configuration (12 §2). ScriptGraphRef is a ResourceId — a document-model type — so
//    document-model does NOT depend on scripting and no cycle exists.
using ScriptGraphRef = ResourceId;

struct ArenaConfig  { bool disc{true}; u32 goal_count{2}; };
struct CombatConfig { enum class Mode { None, CapturePoint, Payload } mode{Mode::None}; };
struct AiConfig     { bool bots_expected{false}; std::optional<ResourceId> nav_intent; };

struct GamemodeConfig {
    std::vector<Symbol64>       target_identities;   // which gametype identities this level targets
    std::optional<ArenaConfig>  arena;
    std::optional<CombatConfig> combat;
    std::optional<AiConfig>     ai;
    std::vector<ScriptGraphRef> scripted_rules;
};

// ── FROMSCRATCH SEAMS-1 (FS_SEAMS1.md §3): the level facts, journaled (LS0). NO NAME: the level name and
//    the parent stay in `identity` + ProjectSettings (D-26/D-29). NO PROVENANCE: a template key or a stock
//    sha is display data the shell keeps beside the project, never here (origin-equivalence compares this).
enum class StoredMode : u8 { Unset, Arena, Combat, Social };   // Unset: inferred (§10.5 fallback only)
struct EngineLimitRequest { u32 thread_scratch_mb{}, physics_zone_stack_mb{}, stack_max_allocs{}; };   // 0 = stock
struct SkySettings { Vec3 colour_linear{}; f32 intensity{}; };
// One kit insertion (K-14): a requires-kit is placed with its parent kit instance's `at`.
struct KitInstance { std::string key; Trs at; u32 counter{}; };
struct LevelFacts {
    StoredMode                mode{StoredMode::Unset};
    EngineLimitRequest       engine_limits;
    std::string              law;    // bakes::serialise(LightAssignment); the bake reads only this. Empty: none chosen
    SkySettings              sky;
    std::vector<KitInstance> kits;   // in insertion order
    std::string              gametype;   // the -gametype Play launches with (M1). Empty: the mode's public one
    bool                     own_post_effects{};   // CGameLevelResource +40 bit 0: the game applies the level's post-effects at load
};

// ── BAKE_LIGHTS_AUTHORING §4.1 (LS0): one light. Every engine field lives in `row`, the 360-byte SGLightParams
//    row. Position (+0x10), orientation (+0x34) and direction (+0x54) are resolved from `pose` (and the owner)
//    when lowered, and every write normalises them to that world pose. The engine id (+0x118) is minted once at
//    creation and never recomputed; stock lights keep theirs. Legality depends on Document::lights alone.
inline constexpr std::size_t kSceneLightRowBytes = 360;
struct SceneLight {
    LightId                id{};            // allocation handle
    std::string            name;            // display only
    std::optional<ActorId> attached_to;     // rigid follow (D10)
    Trs                    pose;            // world when unattached, else local to the owner
    bool                   baked{true};     // our baker includes it; false only with usage bit 0 set
    std::array<u8, kSceneLightRowBytes> row{};
};

// S4P: one edited script constant, stored in the project and applied at export. `site` is the constant's
// place in the stock DLL, encoded by echo::script when the edit is authored; the model never reads it.
struct ScriptConstEdit {
    u64             asset{};
    std::string     node;       // "node_<hex>", as the lift names it
    std::string     port;       // "targetpos.x" for one lane of a vector port
    u64             new_bits{};
    std::vector<u8> site;
    bool operator==(const ScriptConstEdit&) const = default;
};
// X1c: one structural edit of a stock script's exit table, with script::StockEdit's fields (kind is a
// script::StockEditKind: 0 rewire, 1 bypass, 2 disable branch, 3 delete node).
struct StockGraphEdit {
    u8   kind{};
    u64  node{};
    u64  pin_key{};
    u64  to{};
    bool operator==(const StockGraphEdit&) const = default;
};
// BACKDROP: one piece of the level's scene mesh list (the backdrop), by its mesh row and the first index of its
// draws' shared range there; every material pass over that range is the same piece.
struct BackdropPiece {
    u32 mesh_row{};
    u32 first_index{};
    auto operator<=>(const BackdropPiece&) const = default;
};
// BACKDROP2: a backdrop piece drawn with another material of the level. `shaderset` and `element` are the shader row a
// static prop draws that material with; export points every pass over the piece at a scene row naming the three.
struct BackdropMaterial {
    BackdropPiece piece;
    u64           material{};
    u64           shaderset{};
    u32           element{};
    auto operator<=>(const BackdropMaterial&) const = default;
};
// XLEVEL X4: another stock level's backdrop drawn in place of the level's own, on a blank map. The rows are captured
// from the donor's files when it is chosen, so the scene emit stays pure: `rows` are the donor scene's +2888 rows its
// draws use, and `draws` holds, per donor draw, the `rows` index of its +44 and of its +48..+60 extra slots.
struct BackdropSourceRow {
    u64 shaderset{};
    u64 material{};
    u32 element{};
    auto operator<=>(const BackdropSourceRow&) const = default;
};
struct BackdropSource {
    static constexpr u32 kNoRow = 0xFFFFFFFFu;
    std::string                     level;        // empty: the level's own backdrop
    u32                             mesh_rows{};  // the donor list's mesh rows; the PVS's category 0 counts them
    std::vector<BackdropSourceRow>  rows;
    std::vector<std::array<u32, 5>> draws;
    std::vector<u8>                 box_tree;     // the donor scene's CBoxTree nodes (32 bytes each); set by the export, never saved
    bool operator==(const BackdropSource&) const = default;
};
struct StockGraphEdits {
    u64                         asset{};
    std::vector<StockGraphEdit> ops;   // applied in order; never empty (an unedited script has no row)
    bool operator==(const StockGraphEdits&) const = default;
};

// U1a: one proven field of a stock canvas, edited in the project and written at export by canvas_stage.
// `value` holds the field's bytes as codecs::set_field takes them (text without its NUL).
struct CanvasFieldEdit {
    u64             asset{};
    u64             element{};   // the prim's name symbol; the snapshot and journal spell it "0x%016llx"
    std::string     path;      // "text", "rgba", "rect", "size"
    std::vector<u8> value;
    u64             source{};   // U1a2: the stock canvas a map-scoped copy starts from; 0: `asset` itself
    bool operator==(const CanvasFieldEdit&) const = default;
};

// VISZONES (VISZONES_DESIGN rev 1): editable visibility zones. Editor project data; export builds the level's PVS
// from it. A stock zone is a volume of the level's carried PVS; the Document stores only edits to it.
using VisZoneId = u64;                                // stock: kVisStockZoneBit | volume index; user: random, 1 .. 2^62-1
inline constexpr u64 kVisStockZoneBit = 1ull << 63;
// Bit-for-bit: -0.0 != 0.0 and identical NaN payloads are equal, which is what normalization (R13) needs.
inline bool vis_bits_equal(const Obb& a, const Obb& b) noexcept {
    static_assert(sizeof(Obb) == 40 && std::is_trivially_copyable_v<Obb>, "Obb is 10 packed f32");
    return std::memcmp(&a, &b, sizeof(Obb)) == 0;
}
enum class VisZoneMode : u8 {
    Baked      = 0,   // stock zones only: the carried per-cell bits (remapped) decide stock objects
    Rules      = 1,   // the sees list decides (user zones; a stock zone may switch)
    AllVisible = 2,   // everything is drawn from this zone
};
struct VisStockZoneEdit {                             // sorted by volume, unique; an entry equal to the default is removed
    u32                volume{};                      // index into the carried PVS volumes
    bool               deleted{};
    std::optional<Obb> box;                           // world; nullopt = as carried
    VisZoneMode        mode{VisZoneMode::Baked};
    std::string        name;                          // empty = "Stock zone <volume>"
    friend bool operator==(const VisStockZoneEdit& a, const VisStockZoneEdit& b) noexcept {
        return a.volume == b.volume && a.deleted == b.deleted && a.box.has_value() == b.box.has_value() &&
               (!a.box || vis_bits_equal(*a.box, *b.box)) && a.mode == b.mode && a.name == b.name;
    }
};
struct VisUserZone {                                  // sorted by id
    VisZoneId   id{};
    std::string name;
    Obb         box{};                                // world; half in [0.05, 5e4] m per axis
    VisZoneMode mode{VisZoneMode::Rules};             // Rules or AllVisible (Baked refused)
    friend bool operator==(const VisUserZone& a, const VisUserZone& b) noexcept {
        return a.id == b.id && a.name == b.name && vis_bits_equal(a.box, b.box) && a.mode == b.mode;
    }
};
enum class VisSees : u8 { See = 1, Hide = 2 };        // absent = derived (§5.4)
struct VisSeesOverride {                              // sorted by (from, to), from != to, both zones exist
    VisZoneId from{}, to{};
    VisSees   state{};
    bool operator==(const VisSeesOverride&) const = default;   // no floats
};
struct VisZoneModel {
    std::vector<VisStockZoneEdit> stock;
    std::vector<VisUserZone>      user;
    std::vector<VisSeesOverride>  sees;
    std::optional<bool>           automatic;           // computed zone pairs (Q5); absent = an older project = off
    bool operator==(const VisZoneModel&) const = default;      // members' == above
    bool empty() const { return stock.empty() && user.empty() && sees.empty() && !automatic; }
};
enum class VisRuleKind : u8 { Always = 1, Zones = 2 };       // absent = Auto (§5.5)
struct VisObjectRule {                                // sorted by actor, unique
    ActorNameHash          actor{};
    VisRuleKind            kind{};
    std::vector<VisZoneId> zones;                     // sorted, unique; non-empty iff kind == Zones
    bool operator==(const VisObjectRule&) const = default;     // no floats
};

// QO1 (QUEST_PLAN §3.5): the project's optional Quest overrides. Only a Quest export reads them; empty means the
// export decides everything automatically, and a project without them saves as it did before they existed.
enum class QuestWorld : u8 { Project, Lowspec };      // Project (the project's own world) is the default
struct QuestActorOverride {                           // sorted by (actor, kind), unique; Hide is the actor's only one
    enum class Kind : u8 { Hide, ReplaceAsset, LodBias, KeepSeparate };   // KeepSeparate: never merged on Quest
    ActorNameHash actor{};
    Kind          kind{};
    u64           asset{};      // ReplaceAsset: the model drawn on Quest instead; 0 otherwise
    std::int8_t   lod_bias{};   // LodBias: -1 or -2; 0 otherwise
    bool operator==(const QuestActorOverride&) const = default;
};
struct QuestTextureSetting {                          // sorted by texture, unique
    std::string texture;        // the texture's name, as the Q4b encoder keys it
    std::string footprint;      // "" automatic, "raw", or an ASTC block such as "6x6"
    u32         max_size{};     // 0: full size
    bool operator==(const QuestTextureSetting&) const = default;
};
struct QuestOverrides {
    std::optional<u32>               texture_max_dim;   // the project's Quest texture cap, in pixels
    QuestWorld                       world = QuestWorld::Project;
    bool                             fit_budget{};      // read from older projects only; keep_full_size replaced it
    std::vector<QuestActorOverride>  actors;
    std::vector<QuestTextureSetting> textures;
    bool                             keep_all_lights{};   // every runtime light kept at PC intensity (F4 "Keep all lights")
    bool                             keep_full_size{};    // the budget ladder is not applied
    bool empty() const noexcept {
        return !texture_max_dim && world == QuestWorld::Project && !fit_budget && actors.empty() && textures.empty() && !keep_all_lights &&
               !keep_full_size;
    }
    bool operator==(const QuestOverrides&) const = default;
};

// ── The Document. NO origin/provenance/imported/edited field. NO bake cache.
struct Document {
    LevelIdentity         identity;
    std::vector<Actor>    actors;      // canonical order: signed64 by nodeid
    std::vector<Resource> resources;   // canonical order: by (kind, name)
    GamemodeConfig        gamemode;
    SchemaVersion         schema_version{};
    LevelFacts            level;       // FROMSCRATCH LS0
    // The name the map exports and plays under (Export's rename and
    // re-key); empty = ProjectSettings::level_name. NOT identity: no LevelToken is minted from it and no
    // Document byte depends on it; only the export stage reads it. Set only by persist::author_set_map_name.
    std::string           export_name;
    // BAKE_LIGHTS LS0: every light, in exported row order (the order is engine-visible). field_equal compares
    // them in order, ignoring `id`.
    std::vector<SceneLight> lights;
    // S4P: canonical order by (asset, node, port). Set only through persist::author_set_script_const.
    std::vector<ScriptConstEdit> script_const_edits;
    std::vector<CanvasFieldEdit> canvas_edits;   // U1a: sorted by (asset, element, path)
    // X1c: structural edits of stock scripts, by asset. Only persist::author_set_stock_graph_edits writes them.
    std::vector<StockGraphEdits> stock_graph_edits;
    // BACKDROP: the backdrop pieces export leaves undrawn, sorted and unique. Only persist::author_set_hidden_backdrop writes them.
    std::vector<BackdropPiece> hidden_backdrop;
    // BACKDEL1: the backdrop pieces export removes, sorted and unique. Only persist::author_set_deleted_backdrop writes them.
    std::vector<BackdropPiece> deleted_backdrop;
    // BACKDROP2: material swaps on backdrop pieces, sorted by piece, one per piece. Only persist::author_set_backdrop_materials writes them.
    std::vector<BackdropMaterial> backdrop_materials;
    // XLEVEL X4: whose backdrop the level draws. Only persist::author_set_backdrop_source writes it.
    BackdropSource backdrop_source;
    // LIGHTFIX29: statics whose bake a rebake keeps ("Keep original bake"), by nodeid, sorted and unique. Editor-only
    // project data: no map field carries it. Only persist::author_set_kept_bakes writes it.
    std::vector<ActorNameHash> kept_bakes;
    // VISZONES: zone edits, user zones, sees overrides. Editor-only project data. Only persist::author_set_vis_zones writes it.
    VisZoneModel vis_zones;
    // VISZONES: per-actor visibility rules, sorted by actor. Only persist::author_set_vis_rules writes it.
    std::vector<VisObjectRule> vis_rules;
    // QO1: the optional Quest overrides. Editor-only project data. Only persist::author_set_quest_overrides writes it.
    QuestOverrides quest_overrides;
    std::vector<DerivedMark> derived_marks;   // CDN E5: sorted by (kind, name), unique
    std::vector<FeatureOrigin> feature_origins;   // FW: sorted by (subject, key, gate), unique on that triple
    // FWR-4: the body of each records section that did not read, kept verbatim and saved again, so a save cannot turn
    // damaged records into ordinary content. While it is non-empty, Export and Publish are refused.
    std::vector<std::vector<u8>> damaged_feature_origins;
};

inline const StockGraphEdits* find_stock_graph_edits(const Document& doc, u64 asset) noexcept {
    for (const StockGraphEdits& row : doc.stock_graph_edits)
        if (row.asset == asset) return &row;
    return nullptr;
}

// Equality used by origin-equivalence: structural, order-insensitive, ignores allocation-artifact ids.
bool field_equal(const Document&, const Document&) noexcept;

// ── Commands: the single write path. Thread: UI only.
//
// ★ A Command mutates through DocumentEditor, NOT through `Document&` (04 §5, ruling R5).
//    The defect this closes: `struct Restore : Command { Document src; void apply(Document& d){ d = src; } }`
//    compiles cleanly against a `Document&` signature, IS a Command by every mechanical test, and
//    reduces origin-equivalence's "command-built twin" arm to `assemble(D) == assemble(D)`.
//    DocumentEditor has no whole-document assignment, hands out no `Document&`, and cannot be
//    constructed by a Command — so a wholesale restore is UNREPRESENTABLE rather than forbidden.
//    Read access is deliberately present and granular: a twin built by reading a source and REPLAYING
//    N granular authoring operations is exactly what the gate wants (it exercises every authoring
//    path); what is removed is the single opaque assignment that exercises none.
//    `command-granularity` (gates.tsv) makes that mechanical WITHOUT A THRESHOLD: it asserts that no
//    Actor/ComponentInstance/Resource is admitted BY VALUE, so a replay must re-author field by field.
//    (The earlier numeric bar — "operation count >= the Document's element count" — was MET WITH
//    EQUALITY by the attack it named and is DELETED; see the REVISION NOTE below and 04 §5.2.)
// ★ REVISION NOTE — the previous version admitted AGGREGATES BY VALUE (`add_actor(Actor)`,
//   `add_component(ActorId, ComponentInstance)`, `add_resource(Resource)`), and the
//   cheapest possible wholesale reconstruction compiled against it:
//
//       for (const Actor& a : src.actors) { id = e.add_actor(a);                       // struct copied WHOLE
//           for (const auto& c : a.components) e.add_component(id, c); }
//       for (const Resource& r : src.resources) e.add_resource(r);
//
//   "Granular" was therefore *element* granularity, not *field* granularity: no field was ever
//   re-authored, the imported bytes rode through intact, and the command-built twin stayed a copy of
//   the imported arm — while satisfying `command-granularity`'s numeric bar EXACTLY, because that
//   bar had been set at the attack's own output. A threshold the defect it names meets with equality
//   is a disguised waiver.
//
//   Two changes, and the SECOND is the one that matters:
//     1. No aggregate is admitted by value. An actor/component is created empty and every field is
//        set individually, so a replay must re-author rather than copy.
//     2. `origin-equivalence`'s command-built twin is no longer a *computed object* at all — it is a
//        PINNED AUTHORING-JOURNAL FIXTURE (`SR-TWIN-SET`, under `fixture-integrity`). A command that
//        holds a `Document src` cannot be expressed as a serialized `JournaledCommand` log authored
//        offline, because the log's payloads are authoring parameters and there is no Document to
//        reference. That is a provenance property, not a count, and no threshold can be tuned to
//        permit it.
//
//   Resource BODIES remain settable as a unit, deliberately and with the reason stated: a mesh body
//   is 100k vertices and per-field admission would be absurd. A body riding through intact is not a
//   fork — it is what "decoded into the model" means — and whether the body is genuinely modelled is
//   exactly what `codec-corpus-roundtrip` and `model-reconstructs-bytes` measure.
struct BodyPatch;   // document-model/commands.hpp
struct SlotShift;   // document-model/slot_shift.hpp

class DocumentEditor {
public:
    // writes — creation is EMPTY; every field is set individually
    ActorId    create_actor(ActorNameHash nodeid);
    // Undo of a delete: recreates the actor under its ORIGINAL id, so commands, views and the
    // selection that name it stay valid. Refuses an id that is live or a nodeid that is taken.
    // Ids are never reused: create_actor always mints past every id ever issued or restored.
    // position: the actor-list index it had, so undo keeps order; absent or past the end appends.
    void       restore_actor(ActorId, ActorNameHash nodeid, std::optional<std::size_t> position = std::nullopt);
    void       remove_actor(ActorId);
    void       set_actor_name(ActorId, std::string_view);
    void       set_actor_transform(ActorId, const Trs&);
    void       set_actor_parent(ActorId, std::optional<ActorId>);
    void       set_actor_visible(ActorId, bool);
    void       create_component(ActorId, CsNameHash system, Symbol64 instance_name);
    // ★★ D-28. THE SYSTEM IS PART OF THE KEY -- AMENDED under 13 s7 after `SPIKE-G2-Rekey` proved
    //    (actor, name) is NOT UNIQUE. The old signatures could be handed an AMBIGUOUS address, and
    //    the obvious implementation writes to whichever member of a co-named triple came first.
    //
    //    ★ NOT HYPOTHETICAL. The runtime refusal the engineer added fired IMMEDIATELY, on the
    //    Wave-1 `origin-equivalence` TWIN BUILDER, which writes fields by name only. On the three
    //    affected levels it would have written both members of a triple onto the first component,
    //    AND THE ANTI-FORK GATE WOULD HAVE REPORTED GREEN ON A CORRUPTED TWIN. A central protection
    //    was silently corruptible and the corruption would have PRESENTED AS A PASS.
    //
    //    BELT AND BRACES, and the two halves do different jobs: the SIGNATURE makes an ambiguous
    //    address INEXPRESSIBLE by a conforming caller; the RUNTIME REFUSAL catches everything that
    //    predates the change and anything reaching the editor by another route. Keep both.
    void       remove_component(ActorId, CsNameHash system, Symbol64 instance_name);
    // ★★ ATOMIC ACROSS THE CO-NAMED SET, and this is a CORRECTNESS requirement, not a convenience.
    //    Renaming ONE component of a co-named set breaks `CBaseInstanceModelCS`'s bind and
    //    THE GEOMETRY DOES NOT RENDER -- silently, because the engine logs a not-found and carries
    //    on. So the editor renames every component that shares the old name on that actor, in one
    //    command, or it refuses. It is never the user's job to remember the other two.
    //    NOTE THE TRAP THIS CLOSES: renaming the colliding components APART -- the obvious way to
    //    satisfy the refuted "unique per actor" law -- would have broken rendering on exactly the
    //    levels it appeared to repair.
    //    ★ AND IT DELIBERATELY DOES NOT TAKE A SYSTEM, unlike its neighbours below: renaming
    //    SPANS systems by design -- that is the whole point of the co-named set. Recorded here so
    //    the D-28 sweep reads as DECIDED rather than MISSED.
    void       rename_component(ActorId, Symbol64 old_name, Symbol64 new_name);
    void       set_field(ActorId, CsNameHash system, Symbol64 instance_name, FieldId, FieldValue);
    ResourceId create_resource(ResourceKind, ResourceNameHash);
    void       remove_resource(ResourceId);
    // Re-inserts a removed resource under the id it had, at `position` in `resources` (appended when
    // out of range), so an undone removal leaves every reference to it valid. The body is set after.
    void       restore_resource(ResourceId, ResourceKind, ResourceNameHash, std::optional<std::size_t> position = std::nullopt);
    void       set_resource_body(ResourceId, ModelFragment);   // see the note above
    // Rebuilds the listed fields of an opaque body through their deltas, old to new (forward) or back.
    // Refuses, changing nothing, unless every field holds the side it leaves and rebuilds the other.
    void       splice_resource_fields(ResourceId, std::span<const FieldDelta>, bool forward);
    // Applies a native BodyPatch (PERF_TABLES §3.4) in place, forward or back, in O(changed). Refuses, changing
    // nothing, when any step does not match the live body (DM.EDIT.SPLICE_STALE).
    void       edit_resource_fields(ResourceId, const BodyPatch&, bool forward);
    void       shift_slots(const SlotShift&);   // one renumbered system: slot words, the index, one SlotsShifted
    void       set_gamemode(GamemodeConfig);
    // The level facts as one value (only persist::author_set_level_facts calls it)
    // and one actor's scene prop rows as one value (only persist::author_set_scene_rows calls it).
    void       set_level_facts(LevelFacts);
    void       set_actor_scene_rows(ActorId, std::vector<ScenePropRow>);
    // SEAMS-1b: one actor's scene node as one value (only persist::author_set_scene_node calls it).
    void       set_actor_scene_node(ActorId, std::optional<SceneNode>);
    void       set_export_name(std::string);   // only persist::author_set_map_name calls it (never set_level_name)
    // S4P: insert or replace by (asset, node, port), and remove; only persist's script-const command calls them.
    void       set_script_const_edit(ScriptConstEdit);
    void       clear_script_const_edit(u64 asset, std::string_view node, std::string_view port);
    // U1a: insert or replace by (asset, element, path), and remove; only persist's canvas-edit command calls them.
    void       set_canvas_edit(CanvasFieldEdit);
    void       clear_canvas_edit(u64 asset, u64 element, std::string_view path);
    // X1c: the asset's stock graph edit list; empty removes the row. Only persist::author_set_stock_graph_edits calls it.
    void       set_stock_graph_edits(u64 asset, std::vector<StockGraphEdit> ops);
    // BACKDROP: the hidden backdrop pieces, sorted and made unique here. Only persist::author_set_hidden_backdrop calls it.
    void       set_hidden_backdrop(std::vector<BackdropPiece> pieces);
    void       set_deleted_backdrop(std::vector<BackdropPiece> pieces);   // sorted and made unique here
    void       set_backdrop_materials(std::vector<BackdropMaterial> swaps);   // sorted by piece here; the last row for a piece wins
    void       set_backdrop_source(BackdropSource source);
    void       set_kept_bakes(std::vector<ActorNameHash> nodeids);   // sorted and made unique here
    // VISZONES: only persist's vis-zone commands call these, with a model they validated.
    void       set_vis_zones(VisZoneModel model);
    void       set_quest_overrides(QuestOverrides overrides);
    void       set_derived_marks(std::vector<DerivedMark> marks);
    // FW: sorts and de-duplicates; the last row for a (subject, key, gate) triple wins. Called by the step
    // persist::author_set_feature_origins makes and by the snapshot reader.
    void       set_feature_origins(std::vector<FeatureOrigin> origins);
    // FWR-4: only the snapshot reader calls it.
    void       set_damaged_feature_origins(std::vector<std::vector<u8>> sections);
    // Both sorted by actor: each upsert replaces or adds its actor's rule, each removal returns its actor to Auto.
    void       set_vis_rules_delta(std::span<const VisObjectRule> upserts, std::span<const ActorNameHash> removals);
    // ★ D-26. `identity.self` was assignable on the struct but not authorable through the SINGLE
    //   WRITE PATH, so it sat outside command / undo / journal. The editor has to create
    //   ANY map, which means RENAMING one -- and a journal that cannot replay an identity change
    //   diverges on reload. It is a command like everything else, before `DM-Persist` lands.
    //   IT TAKES THE NAME, NOT THE TOKEN, AND THAT IS THE POINT: a LevelToken is opaque with no
    //   accessor, so it cannot be written into a journal at all. A NAME replays deterministically
    //   through `IdentityFactory::mint`, which is what makes the command re-executable.
    void       set_level_name(std::string_view level_name);   // mints identity.self
    void       set_parent_token(LevelToken);          // re-parenting is an authoring op
    // BAKE_LIGHTS LS0: lights. `position` is the index in Document::lights (row order is engine-visible); past
    // the end appends. A created light has a zero row: the command that creates it writes every field.
    LightId    create_light(std::size_t position);
    void       restore_light(LightId, std::size_t position);   // undo of a delete: the id it had
    void       remove_light(LightId);
    void       set_light_name(LightId, std::string);
    void       set_light_pose(LightId, const Trs&);
    void       set_light_attachment(LightId, std::optional<ActorId>);   // the caller rewrites the pose
    void       set_light_baked(LightId, bool);
    void       set_light_row(LightId, const std::array<u8, kSceneLightRowBytes>&);
    // reads — granular only; there is no `const Document&` accessor
    const Actor*    actor(ActorId) const noexcept;
    const Resource* resource(ResourceId) const noexcept;
    std::size_t     actor_count() const noexcept;
    std::size_t     resource_count() const noexcept;
    const LevelFacts& level_facts() const noexcept;
    const SceneLight* light(LightId) const noexcept;
    std::optional<std::size_t> light_index(LightId) const noexcept;
    std::size_t       light_count() const noexcept;
private:
    friend class CommandStack;                        // only the stack can bind one to a Document
    DocumentEditor() = default;
};

struct Command {
    virtual ~Command() = default;
    virtual void        apply (DocumentEditor&) = 0;
    virtual void        revert(DocumentEditor&) = 0;
    virtual std::string label() const = 0;
    virtual CommandId   coalesce_key() const = 0;   // equal keys merge (drag); 0 = never merge
    virtual std::size_t approx_bytes() const = 0;   // for the undo-stack memory bound
};
// A single apply must complete within 8 ms on SR-REF-MACHINE. Larger work uses BulkTransaction.
// Import results arrive through this path too, so an importer also cannot install a Document wholesale.
struct BulkTransaction {
    virtual ~BulkTransaction() = default;
    virtual bool step(DocumentEditor&, std::chrono::milliseconds slice) = 0;   // false when complete
    virtual void abort(DocumentEditor&) = 0;
};
// Derived-data updates are NOT undo entries; they are side-transactions keyed to their trigger.
struct BakeKey { u64 hi{}, lo{}; };
struct DerivedUpdate { CommandId trigger{}; BakeKey key{}; };

} // namespace model

// ─────────────────────────────────────────────────────────────────────────────
// 3. codecs  (depends on: foundation, spec-registry, document-model)
//    THE ONLY byte-touching interface. Thread: any (pure). Stateless; self-registering.
// ─────────────────────────────────────────────────────────────────────────────
struct Codec {
    virtual ~Codec() = default;
    virtual ResourceTypeHash type() const = 0;
    virtual SpecId           layout_spec() const = 0;      // must be Locked
    virtual Result<model::ModelFragment> decode(std::span<const u8>) const = 0;
    virtual Result<std::vector<u8>>      author(const model::ModelFragment&) const = 0;
    // export-selfinverse     : decode(author(f)) == f          (origin-free, product-side, ALWAYS)
    // codec-corpus-roundtrip : author(decode(stock)) == stock  (L-corpus, corpus-anchored)
    // PURE: no getenv, no clock, no RNG, no filesystem (ambient-input-ban).
};

// ─────────────────────────────────────────────────────────────────────────────
// 4. bakes  (depends on: foundation, document-model)
// ─────────────────────────────────────────────────────────────────────────────
struct GiAtlas         { u32 width{}, height{}, slices{}; std::vector<u8> bc6h; };
struct ProbeCubeArray  { u32 face_size{}, probe_count{}, mips{}; std::vector<u8> bc6h; };
struct CollisionBodies { std::vector<u8> phdata; };
struct NavVolume       { std::vector<u8> svo; };
struct VisibilityCounts{ u32 cat0{}, cat1{}; };
struct StreamingManifest { std::vector<u8> raw; };
struct SceneSections   { std::vector<u8> raw; };
struct GpuSidecar      { ResourceTypeHash bucket{}; std::vector<u8> raw; };

using DerivedFragment = std::variant<
    GiAtlas, ProbeCubeArray, CollisionBodies, NavVolume,
    VisibilityCounts, StreamingManifest, SceneSections, GpuSidecar>;

struct BakeUnit   { u64 id{}; };                    // an independently-bakeable slice
struct BakeInputs { const model::Document* doc{};   // the DECLARED view only
                    std::vector<BakeUnit> units; };

struct BakeStage {
    virtual ~BakeStage() = default;
    virtual SpecId     baker_version() const = 0;
    // ★ The LOCKED on-disk layout spec of EVERY artifact this baker emits (ruling R6). Bake outputs
    //   are DerivedFragments, never ResourceKinds, so the old `document-types-locked` — scoped to
    //   "types present in the Document" — could never demand a LOCK for a lightmap, collision body,
    //   SVO, visibility set, streaming manifest or scene layout. A map could therefore export GREEN
    //   with the entire bake half of the package un-LOCKED. Coverage is now OUTPUT-keyed:
    //   `package-artifacts-locked` walks the emitted package index and requires every entry's
    //   declared spec to be Locked.
    virtual std::span<const SpecId> output_specs() const = 0;
    virtual BakeInputs declare_inputs(const model::Document&) const = 0;
    virtual std::vector<BakeUnit> units(const BakeInputs&) const = 0;
    virtual Result<DerivedFragment> bake(const BakeInputs&, BakeUnit) const = 0;
    // Emission is CONDITIONAL: a stage emits nothing when the Document declares no corresponding
    // intent (04 §3.3). If stock shipped no SVO, we emit no SVO.
    virtual bool declared_by(const model::Document&) const = 0;

    // ★★ THE ADMISSIBILITY DECLARATION (12 §7.5.0, FB-4). FROZEN-CONTRACT AMENDMENT under 13 §7.
    //
    // The engine ships NO BVH, collision or scene-bake staleness assert, so a geometrically wrong
    // bake fails SILENTLY in game -- no crash, no warning. For this class the in-engine gate is not
    // the safety net, because the engine is not checking, and OUR OWN ORACLES ARE THE ONLY
    // PROTECTION. `bake-oracle-admissible` was specified to enforce that and had NOTHING TO READ:
    // no member here, no registry artifact, nothing for its four control classes to bind to. A gate
    // with nothing to read is the uncheckable-gate class (13 §5.0). Following R6's own precedent --
    // "the mechanism is in the frozen contract, not in the sentence" -- the declarations are here.
    //
    // A stage that cannot answer all four does not compile, so an inadmissible oracle cannot ship.
    // ★ ONE DEFINITION, NOT TWO. This was declared here first, for the bake class; the
    //   suspension of gate results as evidence makes the same shape binding on every
    //   packet, so it now lives in `verify` (14 s10) and this is an alias. Two copies of a
    //   rule diverge; this project has the scars.
    using OracleDecl = verify::ExitOracle;
    virtual OracleDecl oracle_decl() const = 0;
};

// Pure memoization of BakeStage output. NOT part of the Document; never serialized as authoritative;
// importers may not reference this symbol (layer-check).
// Reference stability: get() returns a shared handle, so a concurrent put()/clear() cannot invalidate
// a reference an assemble stage is holding (14 §5).
class BakeStore {
public:
    std::shared_ptr<const DerivedFragment> get(model::BakeKey) const;   // thread: any
    void put(model::BakeKey, DerivedFragment);                          // thread: any
    void clear();                                                       // legal any time; never changes output
};

// ─────────────────────────────────────────────────────────────────────────────
// 5. assembler  (depends on: foundation, document-model, codecs, bakes, scripting)
// ─────────────────────────────────────────────────────────────────────────────
// ★ Every artifact that enters the package carries the SpecId of its LOCKED layout (ruling R6).
//   There is no overload that omits it, so an artifact with no traceable spec cannot be added at all;
//   `package-artifacts-locked` then only has to assert registry::state(spec) == Locked for every
//   index entry. This covers MODEL fragments and DERIVED (bake) fragments uniformly — the bake half
//   of the package was structurally outside the old Document-keyed gate.
class PackageBuilder {
public:
    void add(ResourceTypeHash type, ResourceNameHash name, SpecId layout, std::span<const u8> bytes);
    // ★ THE SOLE SINK for a LevelToken's value (14 §1). A stage cannot read a token; it can only ask
    //   the builder to write one into an artifact at a stated offset. The builder records the byte
    //   range while writing, so identity ranges are declared BY CONSTRUCTION rather than by a stage
    //   remembering to call declare_identity_range — and `identity-isolation` diffs against ranges
    //   that cannot be forgotten. This is why LevelToken::emit() could be deleted outright.
    void write_identity(ResourceTypeHash type, ResourceNameHash name, u32 offset,
                        const model::LevelToken& tok);
    // For an identity-derived value a stage computes itself (e.g. a name hash folded into a key).
    // Declaring is mandatory; the diff is measured against the declaration, so an undeclared range
    // fails `identity-isolation`'s `undeclared-identity-range` control.
    void declare_identity_range(ResourceTypeHash, ResourceNameHash, u32 offset, u32 length);
    std::size_t artifact_count() const noexcept;
};

class Package {
public:
    u64 content_hash() const noexcept;
    // The package index: one entry per emitted artifact, each bound to the spec that authored it.
    struct IndexEntry { ResourceTypeHash type{}; ResourceNameHash name{}; SpecId layout{}; u32 bytes{}; };
    // Views into the package: a temporary has nothing to lend, so name the package first (FWR-161).
    std::span<const IndexEntry> index() const& noexcept;
    std::span<const IndexEntry> index() const&& = delete;
    // The artifacts' bytes, concatenated in index order. The package owns them: a view stays valid
    // while this package lives, including across a move, and is never shared with another package.
    std::span<const u8> bytes() const& noexcept;
    std::span<const u8> bytes() const&& = delete;
private:
    friend class PackageBuilder;
    Package() = default;          // single-producer: only assemble() can construct one
    std::vector<u8> bytes_;
    std::vector<IndexEntry> index_;
};

// AssembleCtx exposes the Document (read-only), memoized bakes, and the package builder. There is no
// library parameter, no origin accessor, and no ambient access.
class AssembleCtx {
public:
    const model::Document& doc() const noexcept;
    std::shared_ptr<const DerivedFragment> baked(const BakeStage&, BakeUnit);
    PackageBuilder& pkg() noexcept;
    void report(Diagnostic);
};

struct AssemblerStage {
    virtual ~AssemblerStage() = default;
    virtual std::string_view name() const = 0;
    virtual std::span<const ResourceTypeHash> emits() const = 0;   // for the type-coverage gate
    // ★ Does this stage write the level identity into its output? If true it must call
    //   PackageBuilder::declare_identity_range for every such range. `identity-isolation` re-runs
    //   assemble under a second token and requires the diff to be a SUBSET of the declared ranges —
    //   so a stage that secretly branches on the identity is caught by the bytes it moves, and a
    //   stage that lies about `writes_identity` is caught the same way (04 §5).
    virtual bool writes_identity() const = 0;
    virtual void emit(AssembleCtx&) const = 0;
};

// THE one export entry. The Document is the ONLY input.
Result<Package> assemble(const model::Document&);
// The ONLY function that writes package bytes (single-writer).
Status write_package(const Package&, const std::filesystem::path&);

struct PlayOptions { Symbol64 gametype{}; bool offline{true}; };
// Build & Play == assemble + write + launch. No extra stage, no extra content (buildplay-identical).
Status build_and_play(const model::Document&, const PlayOptions&);

// ─────────────────────────────────────────────────────────────────────────────
// 6. capture  (depends on: foundation)   — its own module row
// ─────────────────────────────────────────────────────────────────────────────
struct Pose { Vec3 eye; Quat rot; f32 fovy{}; };

// The engine state that changes the rendered look. Preview and reference are compared ONLY in the
// same context. `sim_time`/`sim_seed` pin animation, mover and particle state (MAJOR-1).
struct PreviewContext {
    Symbol64 gametype{};
    u32      team_state{};
    u32      scene_set_mask{};
    f32      sim_time{};      // seconds since level start — pins mover/animation phase
    u64      sim_seed{};      // particle RNG seed
};

enum class CaptureId : u64 {};
enum class ArtifactKind { ClusteredLightBins, InstanceCustomData, ProbeField, DynamicInstanceGi };

struct Capture {
    CaptureId        id{};
    ResourceNameHash level{};
    PreviewContext   ctx;
    Pose             pose;
    u64              content_hash{};
};

class CaptureStore {
public:
    std::optional<Capture> get(CaptureId) const;
    // Every static-SRV artifact must re-derive from a present capture and byte-compare
    // (capture-derivation).
    Result<std::vector<u8>> derive_artifact(CaptureId, ArtifactKind) const;
};

// ─────────────────────────────────────────────────────────────────────────────
// 7. scripting  (depends on: foundation, spec-registry, document-model, codecs)
// ─────────────────────────────────────────────────────────────────────────────
// ★★ WIDENED, and the reason is measured rather than argued. As first frozen, this IR could not hold a
//    graph reconstructed from a shipped script. An imported level must be as editable as one made in the
//    editor, so its scripts can't travel as opaque bytes; an IR that cannot represent an imported graph
//    would force exactly that.
//
//    Three narrowings, each measured against all 567 shipped scripts by
//    tools/script-harness (SCRIPT_LANE_MEASUREMENTS.tsv, section `frozen_contract`):
//
//      1. `NodeInst::instance_id` was u32. A node id is `(int32 slot) << 32 | (uint32 hash)` and
//         28,505 of the corpus's 100,398 ids share a low dword with another id, so a u32 field
//         cannot tell them apart. The DLL carries a SEPARATE `execute_node_<id>` body per full
//         64-bit id, so narrowing destroys a real distinction.
//         ★ WHAT IT DESTROYS IS NOT SETTLED, AND THIS TYPE DOES NOT DECIDE IT. `OPEN-L8`
//           marks the meaning of slot != 0 as
//           INFERRED from the id layout and the PDB names, NOT established against the engine: it
//           may be a distinct node instance, or a CONTINUATION/RE-ENTRY point of one authored node.
//           The evidence leans to the latter -- slot != 0 ids appear as an execution target 31,304
//           times and as a source 0 times, and 14,214 of 14,434 share a low dword with a slot-0 id
//           in the same graph, whose recovered types are latent/async nodes (DELAYNODE,
//           PLAYSOUNDNODE, PLAYANIMATIONNODE). If that reading is right, an editor that placed each
//           as an authored node would invent 14,434 nodes nobody wrote, which is the OPPOSITE
//           fidelity failure. `NodeId` therefore carries the raw 64 bits and exposes BOTH halves and
//           asserts nothing about what the slot means; whichever way OPEN-L8 settles, the bits are
//           preserved and the presentation is the editor's to decide.
//         RENUMBERING was rejected as a workaround: it changes the node-execution trace identifiers
//         `script-equivalence-corpus` compares, against an isomorphism the design never defines.
//      2. `Transition::to_node` was an i32 whose -1 meant "no successor", while 164 real targets are
//         negative as int64. The sentinel is GONE, not widened: a transition always has a target,
//         and the absence of a successor is the absence of a row. Absence is a predicate.
//      3. There was NO data edge of any kind. The corpus needs FIVE kinds (`06` §6.2.2) and had
//         154,069 facts with nowhere to go.
//
//    ★ These types are the SINGLE definition, used directly by `scripting`'s editor model rather
//      than mirrored by it. A second copy is how two structs that must agree stop agreeing.
namespace script {

// A node id as the shipped DLLs encode it: `(int32 slot) << 32 | (uint32 hash)`. The LAYOUT is
// measured; what a non-zero SLOT MEANS is OPEN-L8 and is not decided here (see the widening note
// above). The ORDERING is measured and is load-bearing: `next_node`'s pivot chain uses `jg`, which
// is signed, and its pivots descend strictly only under a signed reading -- under unsigned the
// negative-slot pivots would be the largest values in the space. This is the one id space in this
// project that does not order unsigned.
struct NodeId {
    u64 raw{};

    constexpr i32 slot() const noexcept { return static_cast<i32>(raw >> 32); }
    constexpr u32 node_hash() const noexcept { return static_cast<u32>(raw); }

    friend constexpr bool operator==(NodeId, NodeId) noexcept = default;
};

// An exit pin, carrying BOTH keys next_node accepts for it. Every one of the 48,425 stock source
// nodes emits both; an edge with one key resolves through one call path and dead-ends through the
// other (`06` §6.2.3).
struct ExitPin {
    bool has_ordinal{};
    u32  ordinal{};
    bool has_name_hash{};
    // 391 of the 1,326 distinct stock pin keys (29.49 %) set bit 63.
    // ★ THE ENGINE IMPOSES NO ORDER ON PIN KEYS AT ALL: `next_node` dispatches them by EQUALITY --
    //   chains of equality tests with no ordered compare of the pin anywhere in the bodies read,
    //   and a corpus-wide pseudocode search for an ordered comparison on the pin returns 0 hits.
    //   Our table orders them UNSIGNED BY CHOICE, and the `signed-pin-order` ablation (403 of 564
    //   scripts broken) holds our emit order and our lookup order to the same choice. An earlier
    //   revision called this an engine law; it is not one, and the distinction matters because a
    //   claim about the engine is checkable against the engine and a choice of ours is not.
    // ★ 254 edges across 9 scripts carry `name_hash == 0xFFFFFFFFFFFFFFFF`, every one on a
    //   negative-slot node. `next_node` tests that value explicitly and separately, immediately
    //   before the test for zero, routing -1 and ordinal 0 to the same target -- it reads as a
    //   SENTINEL, not as a port-name hash. Carried as a key because that is what the table contains;
    //   classifying it is OPEN-L8 territory and is published as a census, not resolved here.
    u64  name_hash{};

    bool complete() const noexcept { return has_ordinal && has_name_hash; }
    friend bool operator==(const ExitPin&, const ExitPin&) = default;
};
using Pin = ExitPin;

// Ordinals are [0, 31] in the shipped corpus and every name hash is >= 64,704,712,519,188,280, so
// this ceiling sits inside a gap of 2.0e15. The harness publishes both ends.
inline constexpr u64 kExitPinOrdinalCeiling = 64;

// A constant as it appears in the compiled body: an IMMEDIATE carries its bits, an RDATA constant
// carries the address of the .rdata cell holding them. `bits` is UNSIGNED and must stay so -- a
// stock immediate reaches 0xFFFFFFFFFFFFFFFF, so a signed read turns a real constant into -1.
struct ConstValue {
    bool is_rdata{};
    u64  bits{};
    friend bool operator==(const ConstValue&, const ConstValue&) = default;
};

// The twelve variable kinds CScriptCRWin10 can author, plus the thirteenth it cannot (`06` §6.2.4:
// there is no `rotationdata` table, so eleven stock rotation variables are settable only
// script-to-script and must never be offered as per-instance authorable fields).
enum class VarKind : u8 {
    Actor, Flag, Real, Int, Symbol, String, Real3, Real4, Real2, SoundSymbol, AssetElement, Bool,
    Rotation,
};

// The variable channels do not carry only variables. Of 32,207 referent mentions in the shipped
// corpus, 389 across 30 scripts name an `event_`, `shuffle_idx_`, `shuffle_rng_`, `shuffle_out_`,
// `toggle_` or `limit_` object instead. The design's variable census does not carry them; they are
// enumerated so the editor can refuse to offer them as variables rather than mislabel them.
// VariableDelegate: `variabledelegate_<node>_<key>`, the int32 counter of a variable's change listener.
enum class ReferentClass : u8 { Variable, Event, Shuffle, Toggle, Limit, VariableDelegate };

struct ReferentRef {
    ReferentClass          cls{ReferentClass::Variable};
    std::string            name;       // the PDB spelling, kept whole
    std::optional<VarKind> var_kind;   // present iff cls == Variable
    friend bool operator==(const ReferentRef&, const ReferentRef&) = default;
};

struct PortRef {
    NodeId      node;
    std::string port;
    friend bool operator==(const PortRef&, const PortRef&) = default;
};

// A PLACE a value can come from. The tag set is ENUMERATED from all 567 shipped scripts, not
// guessed; a tag outside it is refused rather than dropped. `Unknown` and `Conflict` are
// first-class: the lift reaching an operand it cannot name is a fact about the lift, and hiding it
// behind an absent entry is the silent degradation §8 bans.
enum class PlaceKind : u8 {
    Const, RData, Referent, Expression, Port, Derived, Unknown, Conflict,
    Param,   // the enclosing script function's parameter block, at byte offset `bits`
};

struct Place {
    PlaceKind   kind{PlaceKind::Unknown};
    u64         bits{};        // Const / RData
    u32         width{};       // Const / RData, 0 when the lift did not state one
    u32         at{};          // Const / RData: the destination byte the value lands on (a vector lane); 0 = the first
    ReferentRef referent;      // Referent
    std::string name;          // Expression: the body. Port: the owning node's type class.
    PortRef     port;          // Port
    std::vector<Place> contributors;   // Derived
    // ★ DECLARED HERE, DEFINED BELOW, and deliberately not `= default`. A defaulted comparison on a
    //   type holding a std::vector of ITSELF asks the library to compare a container of an
    //   incomplete-at-that-point type; both toolchains accept it, but the out-of-line form is
    //   defined only once the type is complete and needs no such indulgence. The definition below is
    //   also STRUCTURAL, which the defaulted form's convenience would have cost nothing to lose.
    friend bool operator==(const Place&, const Place&);
};

// Structural, so a field added to Place breaks this rather than being silently uncompared.
inline bool operator==(const Place& a, const Place& b) {
    const auto& [a_kind, a_bits, a_width, a_at, a_ref, a_name, a_port, a_contrib] = a;
    const auto& [b_kind, b_bits, b_width, b_at, b_ref, b_name, b_port, b_contrib] = b;
    return a_kind == b_kind && a_bits == b_bits && a_width == b_width && a_at == b_at && a_ref == b_ref
        && a_name == b_name && a_port == b_port && a_contrib == b_contrib;
}

struct NodeInst {
    NodeId      id;
    std::string type_class;          // the `<TYPE>NODE` / `<TYPE>EXPRESSION` symbol, in plaintext
    // Present only when SCR-Catalog has LOCKED it. Absent means the node is FLAGGED AND PLACED
    // (`06` §6.1) -- never dropped, never blank -- and not editable until the catalogue lands.
    std::optional<u64> type_hash;
    // TRUE when the DLL carries an `execute_node_<id>` body. NOT the OPEN-L1 flag: an EXPRESSION
    // node legitimately has none, which is why 38,667 of 100,398 instances clear this bit while
    // only 1,427 are actually dangling. The OPEN-L1 residue is `type_class.empty()`.
    bool has_execute_body{true};
    std::vector<std::pair<std::string, ConstValue>> port_values;
    // Typed per-node properties, once SCR-Catalog LOCKs a type's schema. Empty until then, and
    // compared through the IdSpace rather than by value: a FieldValue may hold a ResourceId, which
    // is allocation-local.
    std::vector<std::pair<FieldId, model::FieldValue>> props;
    // ★ NO operator== ON PURPOSE, and the omission is load-bearing. `model::FieldValue` may hold a
    //   ResourceId, which is ALLOCATION-LOCAL: two equal documents can carry different ones, so a
    //   value comparison would report a spurious difference and mark every reopened project dirty.
    //   Nodes are compared field-by-field in `same_script`, with `props` routed through the IdSpace
    //   like every other field in that file. A defaulted comparison here does not even compile,
    //   which is the right answer arriving early.
};

// EDGE KIND 1 -- execution. One AUTHORED edge; an emitter expands it into the TWO table entries
// next_node needs, so "emitted only the ordinal" is not a state this type can reach.
struct Transition {
    NodeId  from;
    ExitPin pin;
    NodeId  to;
    // TRUE when the lift could not say WHICH ordinal belongs to WHICH name hash, because this
    // source node reaches this target through more than one exit pin: 1,487 of the 59,269
    // (source, target) groups. A LABELLING gap, not a topology one -- every pairing of that group
    // emits the identical table -- so the graph is behaviourally exact and the flag keeps the
    // uncertainty visible instead of presented as knowledge.
    bool pairing_arbitrary{};
    friend bool operator==(const Transition&, const Transition&) = default;
};

// EDGE KIND 2 -- node output port to node input port.
struct DataEdge {
    PortRef src;
    PortRef dst;
    friend bool operator==(const DataEdge&, const DataEdge&) = default;
};

// EDGE KIND 3 -- graph variable to node input port.
struct VariablePortEdge {
    ReferentRef referent;
    PortRef     dst;
    friend bool operator==(const VariablePortEdge&, const VariablePortEdge&) = default;
};

// EDGE KIND 4 -- node to graph variable. 18,036 corpus-wide, and the frozen IR could not hold one.
struct VariableWriteEdge {
    std::string body;
    Place       source;
    ReferentRef referent;
    friend bool operator==(const VariableWriteEdge&, const VariableWriteEdge&) = default;
};

// EDGE KIND 5 -- a literal bound straight onto an input port.
struct LiteralBinding {
    PortRef    dst;
    ConstValue value;
    friend bool operator==(const LiteralBinding&, const LiteralBinding&) = default;
};

// NOT AN EDGE, and the editor may never draw it as one (`06` §6.2.2 consequence 2). It says "fed by
// these places, through an expression this lifter did not decompile" and nothing stronger.
struct DerivedBinding {
    PortRef            dst;
    std::vector<Place> contributors;
    friend bool operator==(const DerivedBinding&, const DerivedBinding&) = default;
};

// An expression body feeding an input port. Distinct from a wire: the port's value is computed by a
// subgraph, and until `SCR-Expressions` lifts it the body is named, not modelled.
struct ExpressionRoot {
    PortRef     dst;
    std::string body;
    friend bool operator==(const ExpressionRoot&, const ExpressionRoot&) = default;
};

// The order a node's expression accessors run in, named by port, as stock's execute_node calls them.
// The probe sees each engine evaluation in sequence; a node with two engine-evaluating accessors and
// no recorded order is refused.
struct AccessorOrder {
    NodeId                   node;
    std::vector<std::string> ports;
    friend bool operator==(const AccessorOrder&, const AccessorOrder&) = default;
};

// A listener counter stock's save_graph writes: `event_<key>` in the event section (group 0), or
// `delegate_<group>_<key>` in the delegate-group section. `node` is the listener that counts with it;
// 0 when nothing but save and load touches it (stock keeps one per event node, listened or not).
// `variable`: a `variabledelegate_<group>_<key>` in the variable-delegate section instead.
struct SaveCounter {
    u64 node{};
    u64 group{};
    u64 key{};
    bool variable{};
    friend bool operator==(const SaveCounter&, const SaveCounter&) = default;
};

// ★ A referent is identified by its NAME, not by a hash. This used to be `u64 name_hash`, and it was
//   unfillable: the script-graph symbol hash is G4 -- UNDETERMINED, a custom 64-bit hash with
//   FNV-1/1a falsified and 65 of 913 values known. Emitting `rad_hash` there would have produced a
//   plausible WRONG key, which is worse than carrying the spelling the PDB actually gives.
struct Variable {
    ReferentRef               ref;
    std::optional<ConstValue> default_value;
    std::optional<u64>        id_key;   // the key script_set_variable accepts in place of the name; none: name only
    friend bool operator==(const Variable&, const Variable&) = default;
};

struct FunctionParam {
    u64     name{};
    VarKind kind{};
    bool    actor_name{};   // a Symbol the module types `actorname`: an actor given by its name
    friend bool operator==(const FunctionParam&, const FunctionParam&) = default;
};

// A script function as its callers see it: where its thread starts, how many may run at once, the
// names the shipped script_function_call starts it under (its own first; the compiler can add an
// alias), the name its refusal logs, and its parameter block in declaration order (funcdata_<name>).
// Once concurrency_k calls run, up to full_k more start at full_start; full_k 0 refuses them.
struct FunctionDef {
    u64    name_hash{};
    NodeId start_node;
    u32    semaphore{};
    u32    concurrency_k{};
    std::vector<u64>           accepted;
    std::string                display;
    std::vector<FunctionParam> params;
    NodeId full_start;
    u32    full_k{};
    friend bool operator==(const FunctionDef&, const FunctionDef&) = default;
};

// ★ D-28 SWEEP, third site: this addresses a component by (actor, name) too. It is NOT amended
//   here because it MIRRORS A SHIPPED ON-DISK RECORD -- changing it would misdescribe the artifact,
//   which is the one thing a codec type may never do. The ambiguity is the GAME'S, and resolving it
//   is `SCR-Reconstruct`'s to establish in-engine. FLAGGED, NOT FIXED, and not silently skipped.
struct Attachment {
    u64      key{};
    Symbol64 actor{};
    Symbol64 component{};
    friend bool operator==(const Attachment&, const Attachment&) = default;
};

// ★ EVERY FIELD HERE IS COMPARED BY `model::field_equal`, AND THAT IS ENFORCED BY THE LANGUAGE:
//   `same_script` in src/document-model/document.cpp DESTRUCTURES this type, so adding a field
//   breaks that translation unit until someone decides how the new field compares. The previous
//   version of that function listed two members by hand and silently ignored the other five, which
//   meant a changed script variable did not mark the project dirty.
struct GraphIR {
    std::string asset;

    std::vector<NodeInst>    nodes;
    std::vector<Transition>  transitions;
    std::vector<Variable>    variables;
    std::vector<FunctionDef> functions;
    std::vector<Attachment>  attachments;

    std::vector<DataEdge>          data_edges;
    std::vector<VariablePortEdge>  variable_port_edges;
    std::vector<VariableWriteEdge> variable_writes;
    std::vector<LiteralBinding>    literal_bindings;
    std::vector<DerivedBinding>    derived_bindings;
    std::vector<ExpressionRoot>    expression_roots;
    std::vector<AccessorOrder>     accessor_orders;

    // The bytes behind every literal that does not fit an immediate: text (type codes 5 and 6),
    // .rdata numbers, and variable defaults wider than 8 bytes. A ConstValue with `is_rdata` set
    // names its bytes here by `bits`. Text is stored without its terminator.
    std::map<u64, std::vector<u8>> literal_pool;

    u32 while_count{};      // thread_data_len = 16 + 4*(while_count + for_count)
    u32 for_count{};
    // Threads the module allocates. 0 means codegen sizes the pool from the graph's entries.
    u32 thread_count{};
    u32 thread_data_count{};   // thread-data blocks (a spawned child shares its parent's); 0 = thread_count
    // Stock's counter layout where it is not `event_<listener>`: save/load write these keys.
    std::vector<SaveCounter> save_counters;
};

struct Dll { std::vector<u8> bytes; Symbol64 name{}; };

struct ScriptBackend {
    virtual ~ScriptBackend() = default;
    virtual std::string_view name() const = 0;                       // "codegen" | "interpreter"
    virtual bool available(std::string* why_not) const = 0;          // false => build BLOCKS with why_not
    virtual Result<Dll> emit(const GraphIR&) const = 0;
};

struct ScriptReconstructor {
    virtual ~ScriptReconstructor() = default;
    virtual Result<GraphIR> reconstruct(const Dll&) const = 0;
};

// Equivalence oracle: node-execution traces recorded through the EXECUTION_BINDINGS
// nodeexecuted/threadfinished callbacks must be identical between backends (06 §9).
struct NodeExecEvent { u32 thread{}; u32 node{}; u64 pin{}; };
struct TraceInputs   { u32 ticks{}; u64 seed{}; };
struct TraceRecorder {
    virtual ~TraceRecorder() = default;
    virtual std::vector<NodeExecEvent> run(const Dll&, const TraceInputs&) = 0;
};

} // namespace script

namespace model { struct ScriptGraphBody { script::GraphIR ir; }; }

// ─────────────────────────────────────────────────────────────────────────────
// 8. renderer  (depends on: foundation, document-model, codecs, bakes, capture)
//    NO window, NO ImGui, NO swapchain — headless-constructible.
// ─────────────────────────────────────────────────────────────────────────────
enum class PixelFormat { Rgba8Unorm, Rgba16Float, R11G11B10Float };
struct RenderTarget { u32 width{}, height{}; PixelFormat fmt{PixelFormat::Rgba8Unorm}; bool offscreen{true}; };
struct Camera       { Pose pose; f32 znear{0.05f}, zfar{500.f}; };
struct FrameStats   { f32 cpu_ms{}, gpu_ms{}; u32 draws{}; };

struct RenderScene {
    const model::Document* doc{};
    const BakeStore*       baked{};
    PreviewContext         ctx;
};

struct Renderer {
    virtual ~Renderer() = default;
    virtual Status     render(const RenderScene&, const Camera&, RenderTarget&) = 0;
    virtual FrameStats last_frame_stats() const = 0;
};

// ─────────────────────────────────────────────────────────────────────────────
// 9. persistence  (depends on: foundation, document-model, codecs)
// ─────────────────────────────────────────────────────────────────────────────
// ★ The SOLE mint for model::LevelToken (14 §1, ruling R5). It lives here, at `echo` scope but
//   implemented in module `persistence`, because `assembler`, `bakes` and `codecs` may not link
//   `persistence` (layers.txt `!forbid`) — so no code in the export path can construct a token to
//   compare against, and `if (id.self == mint("mpl_arena_a"))` is a LINK ERROR, not a review finding.
//   The human-readable level name lives ONLY here and in ProjectSettings; it never enters the
//   Document and never reaches assemble().
class IdentityFactory {
public:
    static model::LevelToken mint(std::string_view level_name);   // == rad_hash(level_name)
    static model::LevelToken null_token() noexcept { return model::LevelToken{}; }
};

namespace persist {

// The project's human-readable settings. NOT part of the Document: the name lives here so that the
// export path cannot read it. The package's engine-visible bytes are hash-derived; the loader
// sidecar `manifest.json` (never read by the engine) carries the name and is written by `dist`.
// Quest export (QUEST_EXPORT_DESIGN §5.1): the platforms an Export writes. Unset in ProjectSettings = both.
// Both false is invalid: the settings UI and the project reader refuse it.
struct ExportTargets {
    bool pc = true, quest = true;
    bool operator==(const ExportTargets&) const = default;
};
enum class QuestRuntime : u8 { Stock, Nevr };   // the Quest runtime the headset pack is made for
struct QuestExportSettings {
    std::optional<std::string> headset_level;            // the stock Quest level the pack replaces; unset = the map's own name
    QuestRuntime               runtime = QuestRuntime::Stock;
    std::optional<std::string> combat_runtime_version;   // the community combat runtime targeted; unset = none
    bool                       headset_test_pack{};      // also write the headset stock-replace pack (a test aid)
    bool operator==(const QuestExportSettings&) const = default;
};

struct ProjectSettings {
    std::string level_name;                       // e.g. "my_arena" — the ONE identity variable
    std::optional<std::string> parent_level_name; // absent only for a root gamespace
    // A custom level the game loads inside stock host `host_level_name` in place of the host's stock
    // sub-level `replaces_sublevel` (stock names). Both absent: the level is not hosted.
    std::optional<std::string> host_level_name;
    std::optional<std::string> replaces_sublevel;
    // Set: the level ships under its own name with a custom copy of the host family, each copy named
    // <stock name><suffix>, and the stock host stays untouched. Unset: it replaces the stock sub-level in place.
    std::optional<std::string> host_copy_suffix;
    // Set: Play uses these launch arguments instead of the Play settings' (an empty string means none).
    std::optional<std::string> play_launch_args;
    // Unset: the project exports for both platforms with the default Quest settings, and saves as before.
    std::optional<ExportTargets>       export_targets;
    std::optional<QuestExportSettings> quest_export;
};

// Immutable bytes shared by every copy: the history, its saved form and an autosave hold one buffer.
class SharedBytes {
public:
    SharedBytes() = default;
    SharedBytes(std::vector<u8>&& bytes)
        : bytes_(bytes.empty() ? nullptr : std::make_shared<const std::vector<u8>>(std::move(bytes))) {}
    SharedBytes(const std::vector<u8>& bytes) : SharedBytes(std::vector<u8>(bytes)) {}
    SharedBytes(std::initializer_list<u8> bytes) : SharedBytes(std::vector<u8>(bytes)) {}

    // The views are lvalue-only: a temporary may hold the last reference to the buffer (FWR-161).
    // std::span's own range constructor still takes a temporary, as it takes a temporary vector.
    const std::vector<u8>& bytes() const& noexcept { return bytes_ ? *bytes_ : empty_bytes(); }
    const std::vector<u8>& bytes() const&& = delete;
    operator const std::vector<u8>&() const& noexcept { return bytes(); }
    operator const std::vector<u8>&() const&& = delete;
    operator std::span<const u8>() const noexcept { return bytes(); }
    std::size_t size() const noexcept { return bytes().size(); }
    bool        empty() const noexcept { return bytes().empty(); }
    const u8*   data() const& noexcept { return bytes().data(); }
    const u8*   data() const&& = delete;
    std::vector<u8>::const_iterator begin() const& noexcept { return bytes().begin(); }
    std::vector<u8>::const_iterator begin() const&& = delete;
    std::vector<u8>::const_iterator end() const& noexcept { return bytes().end(); }
    std::vector<u8>::const_iterator end() const&& = delete;
    u8          operator[](std::size_t i) const noexcept { return bytes()[i]; }
    friend bool operator==(const SharedBytes& a, const SharedBytes& b) noexcept {
        return a.bytes_ == b.bytes_ || a.bytes() == b.bytes();
    }

private:
    static const std::vector<u8>& empty_bytes() noexcept {
        static const std::vector<u8> none;
        return none;
    }
    std::shared_ptr<const std::vector<u8>> bytes_;
};

struct JournaledCommand {
    std::string kind;                 // registered command type name; re-bound via the command factory
    SharedBytes payload;              // the command's serialized parameters
};

struct AssetCacheRef { std::filesystem::path root; };

// A project as read off disk, BEFORE migration. Deliberately schema-agnostic: it is raw bytes plus a
// version, because a file written at an older schema cannot be parsed into the current Document —
// which is exactly what migration exists to solve.
struct RawProject {
    SchemaVersion   version{};
    std::vector<u8> snapshot_bytes;
    std::vector<JournaledCommand> journal;
    AssetCacheRef   assets;
};

struct LoadedProject {
    model::Document doc;
    // ★ D-29. The settings come BACK, because they are what carries the identity. `doc.identity` is
    //   already minted from `settings.level_name` by the time a LoadedProject exists.
    ProjectSettings settings;
    std::vector<JournaledCommand> journal;   // undo history survives save/load
    AssetCacheRef   assets;
};

// ★ D-29 — `save` TAKES THE SETTINGS, AND THE ORACLE BELOW IS WHY.
//
//   As frozen this took only the Document, and the pair was unsatisfiable:
//     * `LevelToken`'s value is private, friended to `IdentityFactory` and `PackageBuilder` alone,
//       so no code in `persistence` can write a token into a file. (`bit_cast`/`memcpy` over the
//       storage compiles; it is the `token-to-integer-conversion` class `no-identity-literals`
//       exists to catch, and defeating the firewall inside the one module that must respect it is
//       not an implementation.)
//     * the Document has no name, by design (§1).
//   So a saved project could not carry its identity and `load()` could not restore it. Measured
//   impact, not a detail: `identity-isolation` reports 92 declared identity ranges and 17,664 bytes
//   of mpl_arena_a's package inside them — a null identity is 17,664 wrong bytes on every map.
//
//   THE NAME IS WHAT ROUND-TRIPS, and it re-mints through `IdentityFactory::mint` on load. Same
//   mechanism as D-26's `set_level_name`, for the same reason: a name replays deterministically, a
//   token cannot even be written down. Two alternatives were considered and are recorded as
//   REJECTED so they are not re-proposed: deriving the name from the FILENAME makes renaming a file
//   silently change a level's identity, which is an invisible identity channel and death #1's exact
//   shape; and recovering it from a `SetLevelName` in the journal fails because the journal is undo
//   history bounded by the undo memory cap and may be truncated — a base state that depends on
//   history is not a base state.
Status              save(const model::Document&, const ProjectSettings&,
                         std::span<const JournaledCommand>, const std::filesystem::path&);
Result<RawProject>  read_raw(const std::filesystem::path&);
Result<LoadedProject> migrate_and_parse(RawProject);      // migrates from RawProject::version to current
Result<LoadedProject> load(const std::filesystem::path&); // = read_raw + migrate_and_parse

// save-load-export-identity: assemble(load(save(D, S)).doc) == assemble(D), byte-identical.
// The round trip through persistence must be INVISIBLE TO THE EXPORTER: identical inputs, identical
// bytes, including the identity ranges.

} // namespace persist

// ─────────────────────────────────────────────────────────────────────────────
// 10. importers  (depends on: foundation, document-model, codecs, scripting, persistence)
// ─────────────────────────────────────────────────────────────────────────────
// ★ D-24 (found IN CONSTRUCTION by `IMP-Archive`, amended under 13 s7). The previous form was
//   `{ std::filesystem::path path; }`, and it CANNOT NAME A STOCK LEVEL: a level is ~90 files spread
//   across ~90 type-directories, so one path names the corpus root OR one file, never "level X
//   inside corpus Y". The proof the old form was wrong is that `ImportProcessor` had ZERO
//   implementations in the tree while the working importer was a free function taking exactly the
//   three fields below. THE CONTRACT NOW DESCRIBES THE THING THAT WORKS.
struct ImportSource {
    std::filesystem::path corpus_root;   // the extracted-type tree
    std::string           level_name;    // the level inside it; identity derives from THIS (03 s2.1)
    std::string           parent_name;   // the parent link, resolved through the tree (03 s2.2)
};

// ★★ D-25 -- THE MOST IMPORTANT INTERFACE DEFECT FOUND IN THIS PROJECT, and it was found in
//    construction rather than at a desk.
//
//    The previous signature returned `Result<unique_ptr<BulkTransaction>>` and nothing else. A
//    caller that FULLY CONFORMED to the contract therefore received a populated Document with NO WAY
//    to learn what fraction of the archive it represents or which types were refused. That is the
//    "loads 12 % and reports success" failure this project exists to prevent -- built into the
//    interface, where it is not one caller's lapse but a GUARANTEE. Coverage rode outside the
//    contract, which makes honesty optional and therefore eventually absent.
//
//    THE COVERAGE REPORT IS NOW UNAVOIDABLE: THE DOCUMENT CANNOT BE OBTAINED WITHOUT IT. Both ride
//    on the return type. Not an `optional`, not a side channel, not a `diagnostics()` a caller may
//    decline to call. ★ A CONTRACT THAT PERMITS A SILENT PARTIAL IMPORT WILL PRODUCE ONE.
struct ImportReport {
    u32 archive_files{};                        // files the level claims
    u32 files_decoded{};                        // files that became model content
    u32 types_seen{};
    u32 types_decoded{};
    std::vector<ResourceTypeHash> types_refused; // NAMED, never merely counted: a count cannot be
                                                 // acted on and cannot be attributed to a packet
    // ABSENT DECODE IS FAIL, NEVER SKIP (04 s4.3). This predicate is the caller's single question,
    // and a false answer is a REFUSAL to claim the import, not a warning to be logged and ignored.
    bool complete() const noexcept {
        return types_refused.empty() && files_decoded == archive_files && types_decoded == types_seen;
    }
};

// The Document and its coverage, inseparable. Destructuring one without the other is not expressible.
struct ImportOutcome {
    std::unique_ptr<model::BulkTransaction> transaction;
    ImportReport                            report;
};

struct ImportProcessor {
    virtual ~ImportProcessor() = default;
    virtual std::span<const std::string_view> extensions() const = 0;
    virtual Result<ImportOutcome> import(const ImportSource&) const = 0;
};

// ─────────────────────────────────────────────────────────────────────────────
// 11. distribution  (depends on: foundation, assembler)
// ─────────────────────────────────────────────────────────────────────────────
namespace dist {

struct MountOptions { std::filesystem::path package; ResourceNameHash level{}; };

Status install_package(const Package&, const std::filesystem::path& maps_dir);
// The loader supports launch-by-level-HASH, which is what keeps the 17 unnamed stock levels testable.
Status launch_by_hash(ResourceNameHash level, const PlayOptions&);

} // namespace dist

// ─────────────────────────────────────────────────────────────────────────────
// 12. shell/ui  — depends on all of the above via Service interfaces only.
// ─────────────────────────────────────────────────────────────────────────────
struct Service { virtual ~Service() = default; virtual std::string_view service_name() const = 0; };
class ServiceLocator {
public:
    void  provide(std::shared_ptr<Service>);
    std::shared_ptr<Service> get(std::string_view name) const;
};

} // namespace echo
