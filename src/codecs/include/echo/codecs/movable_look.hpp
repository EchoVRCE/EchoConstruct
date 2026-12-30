#pragma once
// A movable model names its own shader rows, and the game has movable rows for a part of its materials only. These
// functions pick the stock movable row that comes closest to a look, and write a material for that row.
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

struct MovableHost {
    DynamicInstancing row;
    u16               material_type{};
    u16               blend_mode{};   // the row's pixel shader is written for it: 12 blends with a second colour output
};

struct MovableLook {
    MovableHost      host;
    MaterialResource material;    // for the host's row
    bool             nearest{};   // something of the look has no place on the row
};

// The host for an authored body: by its pass, and by whether it glows.
MovableHost movable_host(u16 material_type, u16 blend_mode, bool glows);

// `material` is the game material `base`, edited or not. Settings move by name, maps by name or by role. A material with
// a shader of its own (class -1) has no settings, and its maps are the shader's: they come from own_shader_maps.inc.
std::optional<MovableLook> movable_look(u64 base, const MaterialResource& material);

// Whether the shader rows a material draws with are written for that one material, so another material with the same
// (empty) settings table looks different on them.
bool has_own_shader(const MaterialResource&);

}  // namespace echo::codecs
