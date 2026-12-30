#pragma once
// The B1 coverage census (MATERIALS_SPLITTER §6.1): for every stock material, the route its Colour, Glow colour
// and Glow strength controls take. Generated from the corpus by material_coverage_tests, which re-derives it
// and fails on any difference; `material_coverage_tests --emit <file>` rewrites the table.
//
// A material drawn with several shaderset rows takes, per control, the latest route any of its rows needs, so
// an Everywhere edit works on every row. Rows come from every level's static-instance table and from every
// scene's +2888 table (the mesh lists CModelCR draws); a material neither draws has no row, and its routes
// come from its own bytes alone.
//
// Route 4 is gated (R2-1): a control left on Convert is one plan_conversion accepts for every draw of every
// model that uses the material. When it refuses, the control is Route::None and `convert` says why.

#include <echo/codecs/material_params.hpp>

#include <span>

namespace echo::codecs {

// Why route 2 does not take the Colour control, when it does not.
enum class TintBlocker : u8 { None, NoRow, NoAlbedoInput, NotOverridable, NoMap };

// What route 4 made of the material. GlowRefused: Colour converts, but no compatible row also glows.
enum class ConvertGate : u8 { NotNeeded, Compatible, GlowRefused, NoDraws, NoCompatibleRow };

struct MaterialCoverage {
    u64            material{};
    Route          colour{}, glow_colour{}, glow_strength{};
    TintBaseSource colour_base{};   // where route 2 takes the Colour map; None unless colour is TextureTint
    TintBaseSource glow_base{};     // the same for Glow colour
    TintBlocker    colour_blocker{};
    u8             rows{};          // distinct (shaderset, element) rows drawing it, saturating at 255
    bool           dynamic{};       // flags bit 13: CPU-refreshed props buffer, still filled from the blob
    ConvertGate    convert{};
};

std::span<const MaterialCoverage> material_coverage();          // ascending by material key (unsigned)
const MaterialCoverage* material_coverage(u64 material);

// How the routes classify a shader input by its name. Layer 0 or unlayered base colour is the Albedo.
InputRole shader_input_role(u64 input_name) noexcept;

}  // namespace echo::codecs
