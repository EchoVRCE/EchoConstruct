#pragma once
// A placed particle emitter's per-instance inputs (CParticleEffectCR `effectparams`, the 32 B SGParticleEffectParam:
// name sym @0, type u32 @8, value f32[4] @12, pad u32 @28) and where the emitter sits in the world. The registry
// carries the element as four opaque u64 leaves; this decodes them, and every edit goes through write_nested,
// which replaces the whole table and returns a NEW instance.
#include <echo_contracts.hpp>

#include <array>
#include <span>
#include <string_view>
#include <vector>

namespace echo::model::particle {

inline constexpr std::string_view kSystem = "CParticleEffectCR";

// ParamType and EffectParam are in echo_contracts.hpp: ParticleEffectEditBody holds them.

bool is_particle(const ComponentInstance&) noexcept;

// Decodes from the four u64 leaves (FieldId 16..19): leaf0 = name; leaf8 = type | v[0]<<32; leaf16 = v[1] | v[2]<<32;
// leaf24 = v[3] | pad<<32. Duplicate names are all listed, in row order.
Result<std::vector<EffectParam>> read_params(const ComponentInstance&);
// The same 32 B rows as raw bytes (an effect asset's D4 default table); refuses a length that is not a multiple of 32.
Result<std::vector<EffectParam>> decode_param_bytes(std::span<const u8> rows32);
// Upserts the FIRST row with that name: an existing row keeps its name and pad words; a new row is appended.
// Refuses an Unknown type or a stored row of unknown type (PARTICLE.PARAM.TYPE_UNKNOWN) and a non-finite value
// (E_FIELD_RANGE).
Result<ComponentInstance> set_param(const ComponentInstance&, const EffectParam&);
// Removes the first row with that name; an absent name returns the instance unchanged.
Result<ComponentInstance> erase_param(const ComponentInstance&, Symbol64 name);

struct EmitterPose {
    Trs  world;
    bool attach_resolved{};   // false when `attachment` is set but names no transform under the actor
};
// actor world x attach x (offset, rot in degrees, scale). The attach point is the actor, or its descendant whose
// nodeid is `attachment`; `ignoreattachrot` keeps the actor's rotation instead of the attach point's.
// O(hierarchy depth).
Result<EmitterPose> emitter_world_pose(const Document&, ActorId, u32 component_index);

// Test-only mutants (one per check, each must turn its check red).
inline bool g_mutant_param_value_at16 = false;
inline bool g_mutant_param_full_row_write = false;
inline bool g_mutant_pose_skip_attach = false;

}  // namespace echo::model::particle
