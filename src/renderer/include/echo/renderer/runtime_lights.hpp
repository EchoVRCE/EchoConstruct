// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#pragma once
// The runtime direct term's lights as the GPU reads them (shaders/runtime_direct_term.hlsli, BK14),
// and its CPU twin. The engine's own SGForwardLight carries the same fields as halves; the packer
// rounds through half so both sides light with the values the game lights with.

#include <span>
#include <vector>

#include <echo/bakes/bake_types.hpp>

namespace echo::render {

inline constexpr u32 kRtDiffuse = 0x1;
inline constexpr u32 kRtSpecular = 0x2;
inline constexpr u32 kRtFog = 0x4;
inline constexpr u32 kRtLightsStatic = 0x8;
inline constexpr u32 kRtLightsVolume = 0x10;
inline constexpr u32 kRtPunctualOcc = 0x40;
inline constexpr u32 kRtDirOcc = 0x80;
// k_primary_dir_light_idx: bakes::directional_slot's row, 7 when none matches; kDirSlotAny passes every
// surface's slot mask.
inline constexpr u32 kDirSlotAny = 0xFFFFFFFFu;

struct RuntimeLightGpu {
    f32 pos[3]; u32 flags;
    f32 dir[3]; f32 range;
    f32 colour[3]; f32 fade_offset;
    f32 atten_n, offset_start, offset_dist, cos_outer;
    f32 cos_inner, falloff; u32 kind; u32 pad;
};
static_assert(sizeof(RuntimeLightGpu) == 80, "runtime_direct_term.hlsli declares RuntimeLight field for field");

// The level's directional-light table: 7 slots of 48 B (0x150 bytes uploaded), each slot
// the directional light the engine packs there.
inline constexpr u32 kLevelDirSlots = 7;

// lights[0, primary_count) is the primary directional light (k_primary_dir_light); [primary_count,
// level_first) are the point and spot lights; [level_first, level_first + level_slots) is the level's
// directional-light table, flags 0 in an empty slot. Only Runtime* routes are drawn: InGi and Ignored
// lights are left out.
struct RuntimeLightSet {
    std::vector<RuntimeLightGpu> lights;
    u32 primary_count{};
    u32 level_first{};
    u32 level_slots{};         // kLevelDirSlots, or 0 when no directional light fills a slot
    u32 other_directional{};   // directional lights besides the primary one (drawn only through the level table)
    // The primary light's cascades: drawn when it casts them (casts_cascades), fitted along its
    // unrounded direction, blurred and margined by its SGLightParams +0x50 filtersize.
    bool cascade_shadowed{};
    Vec3 primary_direction{};
    f32  primary_filter_size{};
    u32  primary_slot{7};   // k_primary_dir_light_idx
};

// The primary directional light's shadow strength is above zero (the ps gate on k_primary_dir_light's
// direction_shadowstrength.y) exactly when the engine raises it to 1: SGLightParams flags carry 0x204
// and either the sun bit without PunOcc or 0x4 with a nonzero +0x150 mask (the view's mask, ANDed with
// it, taken as all bits as the preview takes every light mask). Nothing else writes the strength.
bool casts_cascades(const bakes::BakeLight&);

// The primary directional light is the one with bakes::kSunLightFlag, else the first directional.
// `shade_specular` false clears the specular bit (the preview binds no layer0_specular map).
RuntimeLightSet pack_runtime_lights(std::span<const bakes::BakeLight>, bool shade_specular);

// The editor's "Preview baked-only lights". A light the runtime never adds (usage without kLightUsageRuntime)
// reaches the game only through a bake. With `on`, each such light the bound lightmap was not baked with is drawn
// as a Runtime only light would be, so a new or moved one shows before its bake and a baked one is not lit twice.
// Off, the list is the game's, light for light.
struct BakedOnlyPreview {
    bool             on{};
    std::vector<u64> baked;   // baked_only_light_keys of the lights the bound lightmap was baked with
};
std::vector<u64> baked_only_light_keys(std::span<const bakes::BakeLight>);   // sorted, unique
RuntimeLightSet  pack_runtime_lights(std::span<const bakes::BakeLight>, bool shade_specular, const BakedOnlyPreview&);
// Process-wide: the two-argument pack_runtime_lights packs with it. Off until the editor turns it on, so the
// tools and tests that compare with the game get the game's list.
void set_baked_only_preview(BakedOnlyPreview);
// The baked-only lights the last two-argument pack_runtime_lights drew.
u32 previewed_baked_only_lights();

// A bound lightmap's PunOcc map holds the visibility of the lights it was baked (or shipped) with. A light
// with the PunOcc flag that map never saw, one added or moved since, would be multiplied by another light's
// shadow or by none: it draws unmasked until a bake covers it. Keys are the lights' placement and reach,
// so a colour or brightness edit keeps a light covered.
std::vector<u64>               punocc_light_keys(std::span<const bakes::BakeLight>);   // sorted, unique
std::vector<bakes::BakeLight> unmask_uncovered_punocc(std::span<const bakes::BakeLight>, std::span<const u64> covered);

struct RuntimeSurface {
    Vec3 p, n, v;          // n, v unit; v = normalize(eye - p)
    bakes::Rgb diff_colour;
    bakes::Rgb f0;
    f32 alpha{};
};

// A surface's LPIDX (SGInstanceDataPacked +28): probe | dl << 8 | LightMaskBitFlags << 16. Every light
// needs its light_mask (forward flags >> 16) to meet the surface's; the primary directional light also
// needs dl < 0x80 and dl's bit for its slot [ps_09.ll:4091-4161, 4726-4732]. At dl >= 0x80 the shader
// lights the surface with the level's directional-light table entry dl & 127 instead: no cascades, DirOcc
// where that light's flags ask.
bool primary_reaches(u32 lpidx, u32 primary_slot);

// The primary light's shadow without cascades [ps_09.ll:4721-4723]: DirOcc where forward flag 0x80 asks.
f32 unshadowed_primary(const RuntimeLightGpu& primary, f32 dir_occ);

// The CPU twin of rt_direct, float for float. `primary_shadow` multiplies the primary directional light:
// the cascade result, or unshadowed_primary when the cascades are off.
bakes::Rgb runtime_direct(const RuntimeLightSet&, const RuntimeSurface&, u32 gate, u32 lpidx, f32 primary_shadow, f32 dir_occ,
                          f32 pun_occ, Vec3 eye, f32 fog_density);

}  // namespace echo::render
