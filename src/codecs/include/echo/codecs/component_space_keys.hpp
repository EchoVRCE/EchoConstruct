#pragma once

// The key a level's CComponentSpaceResource declares for each CR table type it ships.
//
// A declaration key is rad_hash(<CS name>), where <CS name> is the component system's name in the
// engine's load-callback registry: CTransformCR is fed by "ncaTransform", CR15NetPhysicsCR by
// "R14NetPhysics", CR15NetGhostLODCR by "R15NetGhostLOD". In all 32 stock component spaces the
// declared keys are exactly the keys of the CR tables the level ships, one each.

#include <echo_contracts.hpp>

#include <span>
#include <string_view>

namespace echo::codecs {

struct ComponentSpaceKey {
    u64              system;     // the model's system key: rad_hash("<type>Win10")
    u64              key;        // rad_hash(cs_name), what the component space declares
    std::string_view type_name;
    std::string_view cs_name;
    u32              stock_levels;   // how many stock levels ship the table
};

u32 stock_level_count() noexcept;

std::span<const ComponentSpaceKey> component_space_keys() noexcept;
const ComponentSpaceKey*           component_space_key(CsNameHash system) noexcept;

// A system that looks `required` up in its gamespace when it initializes. When the level does not
// declare it, the engine raises "<required> not found in gamespace '<level>' during ... initialization"
// (ccomponentsystem.h) and the level fails to load, even when the dependent table has no records.
struct SystemRequirement {
    u64              dependent;   // component-space keys
    u64              required;
    std::string_view dependent_name;
    std::string_view required_name;
};

std::span<const SystemRequirement> system_requirements() noexcept;

}  // namespace echo::codecs
