#pragma once
// BAKE_LIGHTS_AUTHORING §4.2-§4.3, frozen by LS0; packet LM builds scene_lights.cpp. Typed access to a
// model::SceneLight's row, the three use modes and the light legality rules. Offsets are SGLightParams'
// (codecs::SceneLight names every field; LM's test asserts its offsets against that struct).
#include <array>
#include <cstring>
#include <span>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::model {

// SGLightParams +0x00 bits the use modes and the Inspector name.
inline constexpr u32 kLightFlagDiffuse     = 0x1;        // the forward shader adds diffuse (E6)
inline constexpr u32 kLightFlagSpecular    = 0x2;        // ... and specular
inline constexpr u32 kLightFlagLiveShadow  = 0x4;        // spot: runtime shadow caster
inline constexpr u32 kLightFlagActive      = 0x100;      // E5's active-bit precondition
inline constexpr u32 kLightFlagSun         = 0x100000;   // the primary directional
inline constexpr u32 kLightFlagFog         = 0x800;      // runtime volumetric fog (kRtFog) at the level's fog density
inline constexpr u32 kLightFlagShaft       = 0x200;      // runtime light shaft (CGLightShaft; its props at +0xB0)
inline constexpr u32 kLightFlagBakedShadow = 0x400000;   // PunOcc masks it
// The runtime bits a kind prototype carries (0x1, 0x2, 0x20, 0x800, as it has them). Baked only clears them
// until launch LPB settles E5.
inline constexpr u32 kLightRuntimeBits = 0x1 | 0x2 | 0x20 | 0x800;
inline constexpr u32 kLightUsageRuntime = 0x1;           // usage (+0xDC) bit 0: the runtime adds the light
inline constexpr std::size_t kLightEngineIdOffset = 0x118;
inline constexpr std::size_t kMaxDirectionalLights = 7;  // LIGHT.DIR_SLOTS: the +168 table's slots (E12)

enum class LightUse : u8 { Both, RuntimeOnly, BakedOnly };

// §4.3, one row per LightUse in enum order. set_use writes `usage` and `baked`, then only these flag bits:
// the kind prototype's kLightRuntimeBits when `prototype_runtime_bits`, then `clear_flags` cleared, then
// `set_flags` set. Packet LBF flips the BakedOnly row to stock form (ring spot 7's bits, E18) after LPB passes.
struct UseEncoding {
    u32  usage;
    bool baked;
    bool prototype_runtime_bits;
    u32  clear_flags;
    u32  set_flags;
};
inline constexpr std::array<UseEncoding, 3> kUseEncoding{{
    {7, true,  true,  0,                 kLightFlagActive},   // Both
    {7, false, true,  0,                 kLightFlagActive},   // RuntimeOnly
    {6, true,  false, kLightRuntimeBits, kLightFlagActive},   // BakedOnly, until LPB passes
}};
constexpr const UseEncoding& use_encoding(LightUse use) noexcept { return kUseEncoding[static_cast<std::size_t>(use)]; }

struct LightFields {
    LightKind kind{LightKind::Point};
    Rgb  colour_linear{};
    f32  intensity{};
    f32  range{};
    f32  fade_range{};
    f32  cone_outer_deg{}, cone_inner_deg{};   // full cone angles; spots only
    f32  spot_falloff{};
    u32  atten_exponent{2};                    // 1, 2 or 3
    f32  offset_start{};
    bool baked_shadow{};                       // kLightFlagBakedShadow
    bool live_shadow{};                        // kLightFlagLiveShadow
    bool sun{};                                // kLightFlagSun
    u32  light_mask{0xFFFF};
    bool volumetric_fog{};                     // kLightFlagFog
    bool light_shaft{};                        // kLightFlagShaft
};

LightFields read_fields(const SceneLight&);
// §4.2's invariants (cone and cone cosines, penumbra, direction = orientation x +Z, ranges, NaN refused, the
// 0x100 rule as R2-4's census settles it). A kind change re-seeds the undecoded bytes from that kind's prototype,
// keeping colour, intensity, range, pose and engine id. A refusal names the field and leaves the light unchanged.
Status   write_fields(SceneLight&, const LightFields&);
// usage bit 0 clear: BakedOnly (stock 6 and 4); else baked ? Both : RuntimeOnly.
LightUse use_of(const SceneLight&) noexcept;
// Writes kUseEncoding's row only. BakedOnly on a directional is refused LIGHT.DIR_BAKED.
Status   set_use(SceneLight&, LightUse);
// R2-4: a stock row with kLightFlagActive clear never turns on in game; the Inspector says "Starts off".
bool     starts_off(const SceneLight&) noexcept;

// §4.1: legality depends on the lights alone. Every light's §4.2-§4.3 invariants, LIGHT.INERT (usage bit 0
// clear with baked false), LIGHT.DIR_SLOTS (more than kMaxDirectionalLights) and LIGHT.SUN_COUNT.
Status check_lights(std::span<const SceneLight>);

// Row +0x118: the id SetLight* finds the light by (E15). Minted once at creation, never recomputed.
inline u64 light_engine_id(const SceneLight& light) noexcept {
    u64 id = 0;
    std::memcpy(&id, light.row.data() + kLightEngineIdOffset, sizeof id);
    return id;
}
// rad_hash(map_scoped(map_name, light_name)), PHASE2 §5.1.4.
u64 mint_light_engine_id(std::string_view map_name, std::string_view light_name);

// Packet LL builds these two (light_pose.cpp): the lowering's verbatim rule (F13) and D10's import law are
// defined by them, and LM's attach and journal call them.
// The world pose: `pose` unattached, else the owner's world transform composed with it (D10: rigid; an owner's
// scale moves the position, never the range). Refuses LIGHT.OWNER_GONE when attached_to names no actor.
Result<Trs> light_world_pose(const Document&, const SceneLight&);
// The local pose that keeps `world` under an owner at `owner_world`. Refuses an owner with a zero scale.
Result<Trs> light_local_pose(const Trs& owner_world, const Trs& world);

}  // namespace echo::model
