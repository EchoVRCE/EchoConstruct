#pragma once

// CPhysicsResourceWin10 -- the LEVEL COLLISION resource: a CPhData holding one or more bodies,
// each an SPhGeoFull triangle mesh plus an 880-byte scalar/transform tail.
//
// ★★ RUNG 4 NEEDS TWO ARTIFACTS AND THEY NEVER CALL EACH OTHER. `CPhysicsResourceWin10` feeds
//    CPhData (the solver bodies); `CBVHResourceWin10` feeds Embree (the static raycast, LIVE on
//    PC, dead on Quest). Shipping one and not the other produces a level that is half-collidable
//    in a way no count anywhere reports -- so both are modelled here, and `physics_stage`
//    emits both or neither.
//
// ★★★ THE CHANNEL/PROFILE WORD IS AT +0x10 OF THE SCALAR BLOCK, NOT +0x84. `<ECHO_ROOT>\types\
//      COLLISION.md` says +0x84; read there it is 0x00000000 on 1,596 of 1,596 files, which is what
//      a wrong offset looks like rather than what data looks like. Sweeping all 200 slots of the
//      800-byte scalar block, exactly one ever holds a documented preset: +0x10. Censused in
//      recon/collision_vocab/ over 2,818 bodies.
//
// ★★ WHAT IS MODELLED AND WHAT IS CARRIED, stated so the closure number means something.
//    MODELLED: the body count, each body's `geo_flag`, each descriptor-driven array of the
//    SPhGeoFull (its count from the descriptor, its stride from the table below) and that array's
//    bytes, and the three filter words (flags, type mask, exclusion mask). CARRIED VERBATIM: the
//    36-byte CPhData header, the 648-byte SPhGeoFull header's scalars, the other 868 bytes of each
//    tail, and the trailer. A carried
//    byte is a byte this codec cannot author from a model, and `physics_resource_tests` counts
//    them rather than letting them hide.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

// One descriptor-driven array inside an SPhGeoFull. `desc_offset` is where its 16-byte descriptor
// sits in the 648-byte header; the count is read from `desc_offset + 8`.
struct PhysicsArray {
    std::uint32_t             desc_offset{};
    std::uint32_t             stride{};
    std::uint64_t             count{};
    std::vector<std::uint8_t> bytes;     // exactly count * stride
};

// The three words of a body's tail the engine's pair test reads (our notes
// A.2): SPhBodyData::AttachToStream reads scalar +0x10/+0x1C/+0x20 into what becomes
// CPhBody +188 (flags), +212 (type mask) and +216 (exclusion mask). Two bodies collide only if neither's
// exclusion vetoes the other's type: with bit31 clear the exclusion is a blacklist of
// type bits, with bit31 set a whitelist.
struct BodyFilter {
    std::uint32_t flags{};
    std::uint32_t type_mask{};
    std::uint32_t exclusion{};
    friend bool operator==(const BodyFilter&, const BodyFilter&) = default;
    friend auto operator<=>(const BodyFilter&, const BodyFilter&) = default;
};

// One body: an optional SPhGeoFull followed by the 880-byte scalar/transform tail.
struct PhysicsBody {
    std::uint64_t              geo_flag{1};   // bit 0 = the body carries an SPhGeoFull
    std::vector<std::uint8_t>  geo_header;    // the 648 bytes, verbatim; empty when geo_flag has no bit 0
    std::vector<PhysicsArray>  arrays;
    std::vector<std::uint8_t>  tail;          // 880 bytes: 800 scalar + 80 transform

    // The collision channel/profile word. See the header comment for why +0x10.
    std::uint32_t channel() const noexcept;
    void          set_channel(std::uint32_t) noexcept;
    std::uint32_t body_type() const noexcept;           // scalar +0x1C
    void          set_body_type(std::uint32_t) noexcept;
    std::uint32_t exclusion() const noexcept;           // scalar +0x20
    void          set_exclusion(std::uint32_t) noexcept;
    BodyFilter    filter() const noexcept;
    void          set_filter(const BodyFilter&) noexcept;

    // Whether the tail's transform is the identity, so the vertices are world positions.
    bool at_origin() const noexcept;
};

struct PhysicsResource {
    std::vector<std::uint8_t> header;     // the 36-byte CPhData header, verbatim
    std::vector<PhysicsBody>  bodies;
    std::vector<std::uint8_t> trailer;    // the 9 trailing table counts and anything after them
};

// The offsets and strides of every array an SPhGeoFull declares. Published because the encoder and
// the corpus oracle must agree on it; a harness that re-derived this would be measuring its own
// arithmetic. The table is collision_baker.py's AttachToStream order (see the .cpp).
struct PhysicsArraySpec {
    std::uint32_t desc_offset;
    std::uint32_t stride;
};
std::span<const PhysicsArraySpec> physics_array_specs() noexcept;

// Decodes the file. Returns a Blocking diagnostic on ANY inconsistency -- in particular when the
// walk does not close on the file's own length, because a decoder that keeps going past a bad
// descriptor produces confident garbage.
Result<PhysicsResource> decode_physics_resource(std::span<const std::uint8_t>);

// Re-emits the file. Pure: no clock, no filesystem, no ambient input.
Result<std::vector<std::uint8_t>> author_physics_resource(const PhysicsResource&);

// ── The channel vocabulary, as measured ─────────────────────────────────────────────────────────
//
// What each bit gates is read from the PC pair gate (the analogue of
// CPhZone::EvaluateBodiesCanCollide).2 has the gate list.
// For a static level wall against a moving body:
//   bit12  solver contacts on/off: player bodies, discs and physics props (one "plain dynamic" class)
//   bit17  the wall collides with plain dynamic bodies (no bit2, no bit3, not a query proxy)
//   bit18  the wall collides with keyframed/effect bodies (bit3, CPhBody::SetEffectBody_). The player's body
//          (0x9007F9B3) is none, so this bit neither stops players nor lets them pass.
//   bit19  the wall is visible to collision queries: bullets, weapon sweeps, AI sight, cameras and
//          the hand-grab ray. Query mode never checks bit12.
//   bit13/14/15 are narrow-phase modes, not channels. Bits 6, 7, 27, 28 and 31 are carried verbatim.
// "Only the player" or "only the disc" cannot be expressed by a wall's flags word: the player, the disc
// and props are one class at this gate. The type and exclusion masks beside it can (BodyFilter).
inline constexpr std::uint32_t kChannelBitStatic = 1u << 2;
inline constexpr std::uint32_t kChannelBitEffectBody = 1u << 3;
inline constexpr std::uint32_t kChannelBitSolverActive = 1u << 12;
inline constexpr std::uint32_t kChannelBitStaticPartner = 1u << 16;   // may touch static bodies
inline constexpr std::uint32_t kChannelBitPlainDynamicCollides = 1u << 17;
inline constexpr std::uint32_t kChannelBitEffectBodyCollides = 1u << 18;
inline constexpr std::uint32_t kChannelBitQueryVisible = 1u << 19;

// The five words a level's own static world bodies carry, censused over 94 level-keyed bodies in
// recon/collision_vocab/ (73 / 13 / 4 / 2 / 2).
inline constexpr std::uint32_t kChannelBlockAll = 0x800EF0C4u;
inline constexpr std::uint32_t kChannelQueriesOnly = 0x800EE0C4u;    // bit12 clear: bodies pass, rays hit
inline constexpr std::uint32_t kChannelMovementOnly = 0x8006F0C4u;   // bit19 clear: solid, queries pass
inline constexpr std::uint32_t kChannelNoPhysics = 0x8006E0C4u;      // bit12 and bit19 clear
inline constexpr std::uint32_t kChannelBlockAllTriSide = 0x800E90C4u;   // bit13/14 clear: narrow-phase mode only
// What PlayersPass wrote before its exclusion did the work. The player's body is no effect body, so it stopped players.
// Custom words and smoothing shapes of older projects still hold it; custom_collision_spec gives them the working filter.
inline constexpr std::uint32_t kChannelOldPlayersPass = kChannelBlockAll & ~kChannelBitEffectBodyCollides;

// Two words prop assets carry (not level walls). Neither is a "player passes" word: 0x900AF080 has
// bit18 clear and blocks the player in probe.
inline constexpr std::uint32_t kChannelPropAsset = 0x900AF080u;
inline constexpr std::uint32_t kChannelPropAssetNoSolver = 0x900AE080u;

// Type bits, by the names of R15PhysicsEnableExclusionMaskNode's inputs. CR15TeamCS::UpdateTeamFilter adds a team bit to
// every physics body of a player.
inline constexpr std::uint32_t kTypePlayer = 1u << 0 | 1u << 2;   // characterdriver, player: the player's body has both
inline constexpr std::uint32_t kTypeProp = 1u << 1;               // discs and loose props
inline constexpr std::uint32_t kTypeOrange = 1u << 11;
inline constexpr std::uint32_t kTypeBlue = 1u << 12;
inline constexpr std::uint32_t kTypeTouchRay = 1u << 14;   // a reaching hand
inline constexpr std::uint32_t kTypeBullet = 1u << 15;
inline constexpr std::uint32_t kTypeNoTeam = 1u << 19;

// Exclusion masks, each from a stock object.
inline constexpr std::uint32_t kExclusionWhitelist = 0x80000000u;
inline constexpr std::uint32_t kExclusionPlayers = 0x00000005u;        // walls of mpl_lobby_b_arena
inline constexpr std::uint32_t kExclusionDiscOnly = 0x80000002u;       // the arena shields, disc-only rings and blockers
inline constexpr std::uint32_t kExclusionTeamedOnly = 0x80001800u;     // stock arena launch-tube walls
inline constexpr std::uint32_t kExclusionBluePasses = 0x80000802u;     // mpl_arena_a_barrier_tube_cll_blue_rig
inline constexpr std::uint32_t kExclusionOrangePasses = 0x80001002u;   // mpl_arena_a_barrier_tube_cll_red_rig
inline constexpr std::uint32_t kExclusionShotsOnly = 0x80028000u;      // utt_combat_bullet_barrier_2x4
inline constexpr std::uint32_t kTypeBulletBarrier = 0x20000u;          // the same barrier's own type
inline constexpr std::uint32_t kExclusionPlayersPassMoving = 0x8000C002u;   // mpl_cbt_field_energy_barriers: disc, hands, shots

// What a static wall can be made to do from level data: movement (bit12) x queries (bit19) x
// membership of the CBVH (world grab and static traces) x which body types it collides with. The values
// are stored in projects: never renumber them.
enum class CollisionPreset : std::uint32_t {
    BlockAll = 0,           // kChannelBlockAll, in the CBVH
    None = 1,               // no solver triangles, not in the CBVH
    OverlapGrabbable = 2,   // kChannelQueriesOnly, in the CBVH: bodies pass, hands grab, bullets stop
    SolidBulletsPass = 3,   // kChannelMovementOnly, not in the CBVH. No longer offered; older projects keep it
    PlayersPass = 4,        // kChannelBlockAll + kExclusionPlayers
    DiscOnly = 5,           // kChannelBlockAll + kExclusionDiscOnly, not in the CBVH: hands and shots pass too
    TeamedPlayersOnly = 6,  // kChannelBlockAll + kExclusionTeamedOnly
    Custom = 7,             // flags and masks from the component's own fields (custom_collision_of)
    BlueTeamPasses = 8,     // kChannelMovementOnly + kExclusionBluePasses, not in the CBVH
    OrangeTeamPasses = 9,   // kChannelMovementOnly + kExclusionOrangePasses, not in the CBVH
    ShotsOnly = 10,         // kExclusionShotsOnly; a fixed one stops shots through the CBVH, so hands hold it as well
};

struct CollisionPresetSpec {
    CollisionPreset preset;
    BodyFilter      filter;    // what the solver body carries; all zero when `solver` is false
    bool            solver;    // triangles go into a CPhysics body
    bool            raycast;   // triangles go into the CBVH (grab, bullets' static ray, occlusion)
    bool            offered;   // the panel lists it; false for the retired SolidBulletsPass
    friend bool operator==(const CollisionPresetSpec&, const CollisionPresetSpec&) = default;
};
// The fixed presets; Custom is not among them because its words live on each object.
std::span<const CollisionPresetSpec> collision_presets() noexcept;
const CollisionPresetSpec* collision_preset_spec(std::uint32_t preset) noexcept;   // null when unknown or Custom
bool is_collision_preset(std::uint32_t preset) noexcept;                             // a fixed preset or Custom

// Custom: the raw words as typed. Its triangles join the CBVH when a fixed preset with the same words puts them there,
// else when bit19 (query-visible) is set.
CollisionPresetSpec custom_collision_spec(const BodyFilter&) noexcept;

// The fixed preset with exactly this solver filter, if any.
const CollisionPresetSpec* preset_with_filter(const BodyFilter&) noexcept;

// What a surface stops, group by group: all the filter can tell apart on fixed and movable objects alike. The CBVH asks no
// filter, so hands and shots go together.
struct CollisionMatrix {
    bool blue_team{};
    bool orange_team{};
    bool no_team{};
    bool disc{};              // and loose props
    bool hands_and_shots{};   // a hand's grab, bullets, cameras and computer players' sight
    friend bool operator==(const CollisionMatrix&, const CollisionMatrix&) = default;
};
CollisionMatrix collision_matrix(const CollisionPresetSpec&) noexcept;
// The fixed preset that stops exactly these groups, else a Custom spec.
CollisionPresetSpec collision_spec_of(const CollisionMatrix&) noexcept;

// Whether `exclusion` is a value some shipped level body carries at +0x20 (corpus census, COLLPASS.md).
bool is_shipped_level_exclusion(std::uint32_t exclusion) noexcept;
std::span<const std::uint32_t> shipped_level_exclusions() noexcept;

// Whether `word` is one of the words a shipped LEVEL body carries. An authoring path that emits a
// word outside this set is emitting a shape no shipped level has, which is a refusal rather than a
// warning -- the failure it prevents is a surface that behaves as the opposite of what was authored
// with every count, name and hash still correct.
bool is_shipped_level_channel(std::uint32_t word) noexcept;
std::span<const std::uint32_t> shipped_level_channels() noexcept;

// ── CBVHResourceWin10 -- the static-raycast acceleration structure ──────────────────────────────
//
// ★ THE 80-BYTE FORM, NOT THE 64-BYTE ONE. `CUSTOM_MAP_AUTHORING.md` §4.6.9 gives a 64-byte
//   all-zero stub; `D4_newname_staticraycast.md` §2.4 and `STATE_OF_KNOWLEDGE.md` §(f) state that
//   form is REJECTED by the load gate and only the 80-byte form loads -- two CMemBlock descriptors
//   with `flags = 1` at +28 and +60. The later document is checked against the game's gate, so 80 it is.
//   Consumed from our notes rather than re-derived here.
inline constexpr std::size_t kEmptyCbvhBytes = 80;
std::vector<std::uint8_t> author_empty_cbvh();

}  // namespace echo::codecs
